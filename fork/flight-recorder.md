# Flight Recorder

Use the recorder to follow a workload across many steps. Use the DRAM profiler for the order of individual kernel zones. They share L1 and DRAM buffers, so choose one per process.

## Capture a workload

Set `TT_METAL_FLIGHT_RECORDER` to an existing directory. Each process then writes a folder `<pid>/` there:

| File | Content |
| --- | --- |
| `<stream>.<number>` | Rows of one kind, such as op records, trace replays or host events. The header of each file names its columns as a numpy dtype. |
| `definitions.jsonl` | Names of ops, traces and events, and the settings of each opened chip. |

A stream is a series of files that only grow. Read the done flag before the row count so a writer finishing between reads cannot make a partial count look final. Remove a file only after copying its final rows. Without a reader, the process deletes its oldest files to stay inside the buffer size. `stream.hpp` and `hostdev/flight_recorder.h` define the rows.

| Variable | Default | Meaning |
| --- | --- | --- |
| `TT_METAL_FLIGHT_RECORDER_LEVEL` | 1 | 1 records op times, engine counters and NoC words. 2 also times every blocking wait in data movement kernels and keeps the marks that kernels set. |
| `TT_METAL_FLIGHT_RECORDER_BUFFER_MB` | 64 | Budget in MiB for core records per process, with a minimum of two files. Other streams have separate limits. |
| `TT_METAL_FLIGHT_RECORDER_READ` | none | Registers to read from the host and the milliseconds between reads, such as `firmware=100,dram=100,eth=100`. Wormhole only. |

## Device records and loss

Cores keep 48 bits of each timestamp. The host selects the matching time nearest the latest full chip clock sample. This assumes a distance below half a wrap period (about 39 hours at 1 GHz). Read the file header for column widths. The host now writes four bytes for `start_hi` where earlier builds wrote two.

Each participating Tensix core produces one record per program execution. After reporting completion to the dispatcher, the core's BRISC firmware stages the record in L1. Between programs, it writes batches of records to the core's ring in DRAM and updates a progress table in DRAM. When a trace replay arrives, the firmware also saves the core's progress for that replay in the table.

The writes can delay the next launch on that core. The device never waits for the host to read the data. The host checks the progress table and reads new records every 50 ms.

A ring holds a core's newest records, 8,192 or more with `TT_METAL_PROFILER_PROGRAM_SUPPORT_COUNT=5000`. When a chip records faster than its link carries, the reader skips to the newest records and counts the others as overwritten in the `telemetry` stream. The records after a skip have a higher `stretch`. Losses come at the busiest moments, so averages over a recording with many of them are not fair.

### What precision survives

BRISC packs one core's measurements before sending the record to DRAM. In `tt_metal/hw/inc/internal/profiler/flight_recorder.hpp`, `compose` selects the smallest right shift that fits the duration in 16 bits. Engine cycles, waits and kernel marks share that shift. NoC reads and writes share a separate shift based on the larger word count.

For a shift of `s`, a stored value of `v` represents the inclusive range `v * 2^s` through `(v + 1) * 2^s - 1`. With a shift of 2, a stored wait of zero can mean 0 to 3 cycles. Apply this bound per core before summing. The stream preserves the shifts in `flags`. Lossless compression on the host cannot recover the discarded bits.

## Register samples

`TT_METAL_FLIGHT_RECORDER_READ` adds a `readings` stream. Each row has the raw words of one read and the host time before and after it. `source` lines in `definitions.jsonl` give the tile, address and names of the words.

| Group | Registers |
| --- | --- |
| `firmware` | The status block with clock, power, current, temperature and faults. The firmware updates it about every 100 ms. Its clock is about 14 MHz above the one that the cycle counter shows, and holds only for that moment. |
| `dram` | The NoC counters of every DRAM tile, in words of 32 bytes |
| `eth` | Words of 16 bytes that each active Ethernet channel sent and received |

The counters wrap at 32 bits, so keep less than 4 seconds between reads. Reads every 100 ms left the Gemma 4 step time below unchanged within the spread between runs. Reads every 5 ms made it 2.7% longer.

When a chip stops answering, its reader writes an `unreadable` line with the last time it was read into `definitions.jsonl` and ends. The workload and the readers of other chips continue.

## Kernel marks

A record starts when the dispatcher lets the op run. A core loads its next op while the one before still runs on other cores, so the launch message arrives too early to time anything.

At level 2 a kernel on any RISC can set ten values per core and op, numbered 0 to 9. At level 1 both macros compile to nothing.

```cpp
{
    FLIGHT_SPAN(0);  // adds the time until the end of this block
    cb_wait_front(CB_WEIGHTS, 1);
}
FLIGHT_POINT(1);  // keeps the time since the op began, the last one if it runs again
```

[tt-pilot](https://github.com/Stanley5249/tt-pilot) collects these files and answers questions about them.

## Overhead and coverage

Decoding Gemma 4 from a trace on an N300, level 1 made a step 0.13% longer and level 2 0.5%. Inkling 2 Mini took 0.6% longer at level 1. Servers of these models took 0.14% and 2.5% longer at level 1. Two thirds of the cost on the Inkling server comes from reading chip 1, which shares the Ethernet link with the model. Smaller reads cost about as much. Level 2 makes kernels larger. Binaries that no longer fit in the kernel config ring in L1 are sent again before each launch, which can cost more than the waits being measured. The `trace.launch` events show the bytes sent again for each op.

The recorder covers Tensix worker cores and leaves out Ethernet and dispatch cores.
