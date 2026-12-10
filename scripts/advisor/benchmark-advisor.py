"""Run a matched single- or multi-application QNX campaign."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'host'))
from benchmark_campaign import cli

if __name__ == '__main__':
    raise SystemExit(cli())
