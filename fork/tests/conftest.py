import sys
from pathlib import Path

# The scripts run as files and import their siblings, so the tests do the same.
sys.path.insert(0, str(Path(__file__).parents[1] / "scripts"))
