# SPDX-FileCopyrightText: © 2023 Tenstorrent USA, Inc.

# SPDX-License-Identifier: Apache-2.0

import os
import glob
import platform
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from functools import partial
from collections import namedtuple

from pathlib import Path
from setuptools import setup, Extension, find_namespace_packages, find_packages
from setuptools.command.build_ext import build_ext
from setuptools.command.editable_wheel import editable_wheel
from setuptools_scm.version import guess_next_dev_version as _guess_next_dev
from wheel.wheelfile import WheelFile

readme = None

# Read README.md file from project root
readme_path = Path(__file__).absolute().parent / "README.md"
readme = readme_path.read_text(encoding="utf-8")


def get_lib_dir() -> str:
    """
    Inspired by GNUInstallDirs logic:
    default = 'lib'
    upgrade to 'lib64' only on 64-bit Linux that is not Debian/Arch/Alpine.
    """
    libdir = "lib"

    if platform.system() == "Linux":
        # skip lib64 on Debian/Arch/Alpine
        if not (
            Path("/etc/debian_version").exists()
            or Path("/etc/arch-release").exists()
            or Path("/etc/alpine-release").exists()
        ):
            if platform.architecture()[0] == "64bit":
                libdir = "lib64"

    return libdir


# The kernel JIT runs SFPI's compiler, so a wheel without it needs SFPI installed
# separately, such as in /opt/tenstorrent/sfpi.
BUNDLE_SFPI = True


def expand_patterns(patterns):
    """
    Given a list of glob patterns with brace expansion (e.g. `*.{h,hpp}`),
    return a flat list of glob patterns with the braces expanded.
    """
    expanded = []

    for pattern in patterns:
        if "{" in pattern and "}" in pattern:
            pre = pattern[: pattern.find("{")]
            post = pattern[pattern.find("}") + 1 :]
            options = pattern[pattern.find("{") + 1 : pattern.find("}")].split(",")

            for opt in options:
                expanded.append(f"{pre}{opt}{post}")
        else:
            expanded.append(pattern)

    return expanded


def copy_tree_with_patterns(src_dir, dst_dir, patterns, exclude_files=[]):
    """Copy only files matching glob patterns from src_dir into dst_dir, excluding specified files.

    An exclude entry ending in "/" excludes every file under that path, relative to src_dir.
    """
    # Convert exclude_files to a set for faster lookups if there are files to exclude
    exclude_dirs = tuple(entry for entry in exclude_files if entry.endswith("/"))
    exclude_files = set(exclude_files) if exclude_files else None

    for pattern in expand_patterns(patterns):
        full_pattern = os.path.join(src_dir, pattern)
        matched_files = glob.glob(full_pattern, recursive=True)
        print(f"copying matched_files: {matched_files}")
        for src_path in matched_files:
            if os.path.isdir(src_path):
                continue
            rel_path = os.path.relpath(src_path, src_dir)
            # Only check for exclusions if we have files to exclude
            if exclude_files is not None:
                filename = os.path.basename(rel_path)
                if filename in exclude_files or rel_path.startswith(exclude_dirs):
                    print(f"excluding file: {rel_path}")
                    continue
            dst_path = os.path.join(dst_dir, rel_path)
            os.makedirs(os.path.dirname(dst_path), exist_ok=True)
            shutil.copy2(src_path, dst_path)


def copy_required_files(src_dir, dst_dir, patterns):
    """Copy files like copy_tree_with_patterns, but fail when a pattern matches nothing."""
    for pattern in expand_patterns(patterns):
        assert glob.glob(os.path.join(src_dir, pattern)), f"{pattern} matches nothing in {src_dir}"
    copy_tree_with_patterns(src_dir, dst_dir, patterns)


def check_sfpi_version(source_dir):
    """Fail when runtime/sfpi is not the SFPI release that tt_metal/sfpi-version pins."""
    pinned = re.search(r"^sfpi_version='(.+)'$", (source_dir / "tt_metal/sfpi-version").read_text(), re.M)
    built = re.search(r"^Version: (.+)$", (source_dir / "runtime/sfpi/README.md").read_text(), re.M)
    assert pinned and built, "Cannot read the SFPI versions"
    assert (
        pinned[1] == built[1]
    ), f"runtime/sfpi is SFPI {built[1]}, but tt_metal/sfpi-version pins {pinned[1]}; rebuild to fetch it"


class EnvVarNotFoundException(Exception):
    pass


def attempt_get_env_var(env_var_name):
    if env_var_name not in os.environ:
        raise EnvVarNotFoundException(f"{env_var_name} is not provided")
    return os.environ[env_var_name]


def get_is_srcdir_build():
    build_dir = CMakeBuild.get_working_dir()
    assert build_dir.is_dir()
    git_dir = build_dir / ".git"
    return git_dir.exists()


def get_metal_local_version_scheme(metal_build_config, version):
    if version.dirty:
        return f"+g{version.node}"
    else:
        return ""


def get_metal_main_version_scheme(metal_build_config, version):
    # Safety net
    if version is None:
        return "0.0.0.dev0"

    if getattr(version, "exact", False):
        # Exact tag (release/rc/dev*) already normalized by packaging
        return version.format_with("{tag}")

    # Untagged commit → let setuptools_scm choose X.Y.Z.devN
    return _guess_next_dev(version)


def get_version(metal_build_config):
    return {
        "version_scheme": partial(get_metal_main_version_scheme, metal_build_config),
        "local_scheme": partial(get_metal_local_version_scheme, metal_build_config),
    }


def get_from_precompiled_dir():
    """Additional option if the precompiled C++ libs are already in-place."""
    precompiled_dir = os.environ.get("TT_FROM_PRECOMPILED_DIR", None)
    return Path(precompiled_dir) if precompiled_dir else None


@dataclass(frozen=True)
class MetaliumBuildConfig:
    from_precompiled_dir = get_from_precompiled_dir()


metal_build_config = MetaliumBuildConfig()


# WORKAROUND: make editable installation work
#
# The setuptools generates `MetaPathFinder` and hooks them to the python import machinery (via `sys.meta_path`),
# to be able to resolve imports of packages in editable installation. These finders are used as a fallback
# when python isn't able to find the package from the `sys.path`.
#
# However, their logic isn't able to resolve `import ttnn` properly. The problem is that the `ttnn` package
# is contained in the `ttnn` directory, which is a subdirectory of the root of the repository. If we execute
# `import ttnn` from the root of the repository, the `importlib` will find the top-level directory `ttnn` and
# won't fallback to the `MetaPathFinder` logic.
#
# To workaround this, we create our `.pth` file and add it to the editable wheel. Python will automatically
# load this file and populate the `sys.path` with the paths specified in the `.pth` file.
#
# NOTE: Needs `wheel` to be installed.
class EditableWheel(editable_wheel):
    def run(self):
        # Build the editable wheel first.
        super().run()

        # Create a .pth file with paths to the repo root, ttnn, tools and tt-llk/tools/python directories.
        # This file gets loaded automatically by the python interpreter and its content gets populated into `sys.path`;
        # i.e. as if these paths were added to the PYTHONPATH.
        pth_filename = "ttnn-custom.pth"
        pth_content = (
            f"{Path(__file__).parent}\n{Path(__file__).parent / 'ttnn'}\n{Path(__file__).parent / 'tools'}\n"
            f"{Path(__file__).parent / 'tt_metal' / 'tt-llk' / 'tools' / 'python'}\n"
        )

        print(f"EditableWheel.run: adding {pth_filename} to the wheel")

        # Find .whl file in the dist_dir (e.g. `ttnn-0.59.0rc42.dev21+gg66363d962a-0.editable-cp310-cp310-linux_x86_64.whl`)
        wheel = next((f for f in os.listdir(self.dist_dir) if f.endswith(".whl") and "editable" in f), None)

        assert wheel, f"Expected to see editable wheel in dist dir: {self.dist_dir}, but didn't find one"

        # Add the .pth file to the wheel archive.
        WheelFile(os.path.join(self.dist_dir, wheel), mode="a").writestr(pth_filename, pth_content)


class CMakeBuild(build_ext):
    @staticmethod
    def get_build_env():
        env = os.environ.copy()
        # clang-20 is the default toolchain on x86_64/aarch64; on hosts without it
        # (e.g. riscv64) leave CXX alone so build_metal.sh picks its per-arch toolchain file.
        if shutil.which("clang++-20"):
            env["CXX"] = "clang++-20"
        return env

    @staticmethod
    def get_working_dir():
        working_dir = Path(__file__).parent
        assert working_dir.is_dir()
        return working_dir

    # This should only run when building the wheel. Should not be running for any dev flow
    # Taking advantage of the fact devs run editable pip install -> "pip install -e ."
    def run(self) -> None:
        if self.is_editable_install_():
            assert get_is_srcdir_build(), f"Editable install detected in a non-srcdir environment, aborting"
            return

        build_env = CMakeBuild.get_build_env()
        source_dir = (
            metal_build_config.from_precompiled_dir
            if metal_build_config.from_precompiled_dir
            else CMakeBuild.get_working_dir()
        )
        assert source_dir.is_dir(), f"Source dir {source_dir} seems to not exist"

        if metal_build_config.from_precompiled_dir:
            build_dir = source_dir / "build"
            assert (build_dir / "lib").exists() and (
                source_dir / "runtime"
            ).exists(), "The precompiled option is selected via `TT_FROM_PRECOMPILED` \
            env var. Please place files into `build/lib` and `runtime` folders."
        else:
            # Determine desired build type for wheel builds (e.g., Release, Debug, RelWithDebInfo)
            build_type = os.environ.get("CIBW_BUILD_TYPE", "Release")
            build_dir = source_dir / f"build_{build_type}"
            # We indirectly set a wheel build for our CMake build by using BUILD_SHARED_LIBS. This does the following things:
            # - Bundles (most) of our libraries into a static library to deal with a potential singleton bug error with tt_cluster (to fix)
            build_script_args = ["--build-static-libs", "--release"]

            if "CIBUILDWHEEL" in os.environ:
                cmake_args = [
                    "cmake",
                    "-B",
                    build_dir,
                    "-G",
                    "Ninja",
                    f"-DCMAKE_BUILD_TYPE={build_type}",
                    f"-DCMAKE_INSTALL_PREFIX=build_{build_type}",
                    "-DBUILD_SHARED_LIBS=ON",
                    "-DTT_INSTALL=ON",
                    "-DTT_UNITY_BUILDS=ON",
                    "-DTT_ENABLE_LIGHT_METAL_TRACE=ON",
                    "-DWITH_PYTHON_BINDINGS=ON",
                    "-DTT_USE_SYSTEM_SFPI=ON",
                    "-DENABLE_CCACHE=TRUE",
                    # The wheel leaves out the matmul config model blob (ttnn/ttnn/matmul_model/__init__.py)
                    "-DTT_MATMUL_MODEL_FETCH=OFF",
                ]

                # Add Tracy flags if enabled
                if os.environ.get("CIBW_ENABLE_TRACY") == "ON":
                    cmake_args.extend(
                        [
                            "-DENABLE_TRACY=ON",
                        ]
                    )
                else:
                    cmake_args.extend(
                        [
                            "-DENABLE_TRACY=OFF",
                        ]
                    )

                # Add LTO flags if enabled
                if os.environ.get("CIBW_ENABLE_LTO") == "ON":
                    cmake_args.extend(
                        [
                            "-DTT_ENABLE_LTO=ON",
                        ]
                    )

                cmake_args.extend(["-S", source_dir])

                subprocess.check_call(cmake_args)
                subprocess.check_call(
                    [
                        "cmake",
                        "--build",
                        build_dir,
                    ]
                )
                subprocess.check_call(
                    [
                        "cmake",
                        "--install",
                        build_dir,
                    ]
                )
            else:
                subprocess.check_call(["./build_metal.sh", *build_script_args], cwd=source_dir, env=build_env)

        # Some verbose sanity logging to see what files exist in the outputs
        subprocess.check_call(["ls", "-hal"], cwd=source_dir, env=build_env)
        subprocess.check_call(["ls", "-hal", str(build_dir / "lib")], cwd=source_dir, env=build_env)
        subprocess.check_call(["ls", "-hal", "runtime"], cwd=source_dir, env=build_env)

        # Copy needed C++ shared libraries and runtime assets into wheel (sfpi, FW etc)
        lib_patterns = ["_ttnn.so", "_ttnncpp.so", "libtt_metal.so", "libtt-umd.so*", "libtt_stl.so", "libtracy.so*"]
        runtime_patterns = [
            "hw/**/*",
        ]
        runtime_exclude_files = []
        if BUNDLE_SFPI:
            runtime_patterns.append("sfpi/**/*")
            # The JIT runs riscv-tt-elf-g++, which runs cc1plus, lto1, as, and ld.
            # Debuggers, profilers, and the manuals stay out.
            runtime_exclude_files = [
                *(
                    f"riscv-tt-elf-{tool}"
                    for tool in (
                        "addr2line",
                        "c++filt",
                        "elfedit",
                        "gcov",
                        "gcov-dump",
                        "gcov-tool",
                        "gdb",
                        "gdb-add-index",
                        "gprof",
                        "gstack",
                        "lto-dump",
                        "run",
                        "size",
                        "strings",
                    )
                ),
                "g++-mapper-server",
                "sfpi/compiler/share/",
            ]
            check_sfpi_version(source_dir)
        ttnn_patterns = [
            # These weren't supposed to be in the JIT API, but one file currently is
            "api/ttnn/tensor/enum_types.hpp",
        ]
        ttnn_cpp_patterns = [
            "ttnn/kernel/**/*",
            # Every per-op kernel directory (kernels/, kernels_ng/, kernels_dfb/, kernels_qsr/, ...), as the Quasar
            # ops' CMake kernels FILE_SET globs them: in a wheel, kernel includes resolve against this copy.
            "ttnn/operations/**/kernels*/**/*",
            "ttnn/operations/**/shared_with_host/**/*",
            "ttnn/operations/**/hostdevcommon/**/*",
            "ttnn/operations/kernel_helper_functions/*",
            "ttnn/operations/ccl/**/*",
            "ttnn/operations/data_movement/**/*",
            "ttnn/operations/moreh/**/*",
            "ttnn/kernel/*",
            # Kernel-library JIT headers are organized into nested API domains (for example,
            # eltwise/core and eltwise/unary). Keep this recursive so every migrated kernel sees
            # the same header tree in an installed wheel as it does in a source checkout.
            "ttnn/kernel_lib/**/*.{hpp,inl}",
            "ttnn/operations/normalization/kernel_util/**/*",
            # The matmul config model pin (ttnn/ttnn/matmul_model/__init__.py)
            "ttnn/operations/matmul/device/config/model/matmul_model.json",
        ]
        tt_metal_patterns = [
            "api/tt-metalium/buffer_constants.hpp",
            "api/tt-metalium/experimental/fabric/fabric_edm_types.hpp",
            "core_descriptors/*.yaml",
            "fabric/hw/**/*",
            "fabric/mesh_graph_descriptors/*.yaml",
            "fabric/mesh_graph_descriptors/*.textproto",
            "fabric/impl/kernels/edm_fabric/fabric_erisc_router.cpp",
            "fabric/impl/kernels/tt_fabric_mux.cpp",
            "fabric/impl/kernels/tt_fabric_mux_v2.cpp",
            "fabric/impl/kernels/tt_fabric_mux_v2_forwarder.hpp",
            "fabric/impl/kernels/tt_fabric_mux_v2_manager.hpp",
            "fabric/impl/kernels/tt_fabric_mux_v2_kernel_common.hpp",
            "hw/**/*",
            "hostdevcommon/api/hostdevcommon/**/*",
            # The Tensor prefetcher kernels and the host/device shared headers they include:
            # a wheel run resolves kernel includes against the wheel, not TT_METAL_HOME.
            "impl/buffers/kernels/**/*",
            "impl/buffers/tensor_prefetcher_fifo.hpp",
            "impl/buffers/tensor_prefetcher_request.hpp",
            "impl/dispatch/kernels/**/*",
            "impl/streaming_profiler/kernels/**/*",
            "include/**/*",
            "kernels/**/*",
            "tt-llk/**/*",
            "tools/profiler/**/*",
            "soc_descriptors/*.yaml",
            "sfpi-version",
            "pre-compiled/**/*",
        ]
        copy_tree_with_patterns(build_dir / get_lib_dir(), self.build_lib + f"/ttnn/build/lib", lib_patterns)
        copy_tree_with_patterns(build_dir, self.build_lib + "/ttnn/build/lib", ["sfpi-version.json"])
        copy_tree_with_patterns(
            source_dir / "runtime", self.build_lib + "/ttnn/runtime", runtime_patterns, runtime_exclude_files
        )
        if BUNDLE_SFPI:
            # GCC, binutils, and newlib are GPL; runtime/sfpi/README.md names their sources.
            copy_tree_with_patterns(source_dir / "tt_metal/sfpi-licenses", self.build_lib + "/ttnn/runtime/sfpi", ["*"])
        # tools/tracy/common.py finds these under TT_METAL_HOME, which can be the installed ttnn directory.
        copy_required_files(
            build_dir,
            self.build_lib + "/ttnn/build",
            [
                "tools/profiler/bin/tracy-capture",
                "tools/profiler/bin/tracy-csvexport",
                "profiler/build_wasm/{index.html,favicon.svg,tracy-profiler.js,tracy-profiler.wasm}",
            ],
        )
        # The tools and viewer link these, so their notices travel with the binaries.
        tracy_licenses = self.build_lib + "/ttnn/build/profiler/licenses"
        copy_required_files(
            source_dir / "tt_metal/third_party", tracy_licenses, ["tracy/LICENSE", "tracy/public/libbacktrace/LICENSE"]
        )
        # The viewer build records the checkout of each dependency that CPM fetched, which a shared CPM cache can hold
        # beside other versions.
        wasm_cache = (build_dir / "profiler/build_wasm/CMakeCache.txt").read_text()
        for package, patterns in {
            "capstone": ["LICENSES/{LICENSE.TXT,LICENSE_BSD_3_CLAUSE.txt,LICENSE_LLVM.TXT}"],
            "freetype": ["LICENSE.TXT", "docs/{FTL.TXT,GPLv2.TXT}"],
            "ImGui": ["LICENSE.txt"],
            "json": ["LICENSE.MIT"],
            "md4c": ["LICENSE.md"],
            "PPQSort": ["LICENSE"],
            "zstd": ["{LICENSE,COPYING}"],
        }.items():
            checkout = re.search(rf"^CPM_PACKAGE_{package}_SOURCE_DIR:INTERNAL=(.+)$", wasm_cache, re.M)
            assert checkout, f"The Tracy viewer build records no checkout of {package}"
            copy_required_files(Path(checkout[1]), f"{tracy_licenses}/{package.lower()}", patterns)
        copy_tree_with_patterns(source_dir / "ttnn", self.build_lib + "/ttnn", ttnn_patterns)
        copy_tree_with_patterns(source_dir / "ttnn/cpp", self.build_lib + "/ttnn/ttnn/cpp", ttnn_cpp_patterns)
        matmul_model_pin = (
            Path(self.build_lib) / "ttnn/ttnn/cpp/ttnn/operations/matmul/device/config/model/matmul_model.json"
        )
        assert matmul_model_pin.is_file(), f"{matmul_model_pin} is missing: ttnn can't download the matmul config model"
        copy_tree_with_patterns(source_dir / "tt_metal", self.build_lib + "/ttnn/tt_metal", tt_metal_patterns)

        # Move built final built _ttnn SO into appropriate location in ttnn Python tree in wheel
        assert len(self.extensions) == 1, f"Detected {len(self.extensions)} extensions, but should be only 1: ttnn"
        ext = list(self.extensions)[0]
        fullname = self.get_ext_fullname(ext.name)
        filename = self.get_ext_filename(fullname)

        build_lib = self.build_lib
        full_lib_path = build_lib + "/" + filename

        dir_path = os.path.dirname(full_lib_path)
        if not os.path.exists(dir_path):
            os.makedirs(dir_path)

        dest_ttnn_build_dir = self.build_lib + "/ttnn/build"
        src = os.path.join(dest_ttnn_build_dir, build_constants_lookup[ext].so_src_location)
        self.copy_file(src, full_lib_path)
        os.remove(src)

    def is_editable_install_(self):
        return self.inplace


packages = find_packages(where="ttnn", exclude=["ttnn.examples", "ttnn.examples.*"])
packages += find_packages("tools")
# tt-scope: ship the models/ subtrees that tt_transformers imports, with
# its model parameters, so a wheel install needs no tt-metal checkout.
models_roots = (
    # tt_transformers holds only an import alias for ttt_compat since v0.82.0-dev20261101.
    "tt_transformers",
    "ttt_compat",
    "common",
    "perf",
    "demos.utils",
    "demos.gpt_oss.tt",
    "demos.gpt_oss.utils",
    "demos.multimodal.gemma3",
)
packages += [
    f"models.{name}"
    for name in find_namespace_packages("models", exclude=["*.tests", "*.tests.*"])
    if any(name == root or name.startswith(f"{root}.") for root in models_roots)
]
# Shared perf counter package owned by tt-llk (header parsers + metric engine), imported by tracy.
packages += ["tt_llk_perf"]
# models.common re-exports this top-level package since v0.80.0.
packages += find_packages(include=["tt_py_test_utils_common", "tt_py_test_utils_common.*"])

# Empty sources in order to force extension executions
ttnn_lib_C = Extension("ttnn._ttnn", sources=[])

ext_modules = [ttnn_lib_C]

BuildConstants = namedtuple("BuildConstants", ["so_src_location"])

build_constants_lookup = {
    ttnn_lib_C: BuildConstants(so_src_location="lib/_ttnn.so"),
}


setup(
    url="http://www.tenstorrent.com",
    use_scm_version=get_version(metal_build_config),
    packages=packages,
    package_dir={
        "": "ttnn",
        "tracy": "tools/tracy",
        "triage": "tools/triage",
        "models": "models",
        "tt_llk_perf": "tt_metal/tt-llk/tools/python/tt_llk_perf",
        "tt_py_test_utils_common": "tt_py_test_utils_common",
    },
    package_data={
        "models": ["**/*.json", "**/*.yaml"],
        # Folders such as Llama-3.2-1B-Instruct are not package names.
        "models.ttt_compat": ["model_params/**/*"],
    },
    # setuptools-scm adds every tracked file under a package as data; skip tests.
    exclude_package_data={"": ["tests/*"]},
    ext_modules=ext_modules,
    cmdclass=dict(build_ext=CMakeBuild, editable_wheel=EditableWheel),
    zip_safe=False,
    long_description=readme,
    long_description_content_type="text/markdown",
    entry_points={"console_scripts": ["tt-triage = triage.triage:main"]},
)
