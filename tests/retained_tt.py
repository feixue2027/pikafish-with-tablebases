"""Repeat a fixed-depth endgame search in one UCI session, retaining the TT."""

import argparse
from pathlib import Path
import re
import subprocess


FEN = "3ak1b2/4a4/4bn3/8R/9/9/4pp3/9/4A4/1N2K4 w - - 0 1"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--threads", type=int, default=1)
    parser.add_argument("--hash", type=int, default=128, help="TT size in MiB")
    parser.add_argument("--depth", type=int, default=23)
    parser.add_argument("--runs", type=int, default=12)
    parser.add_argument("--nodes", type=int, default=20_000_000, help="limit per search")
    args = parser.parse_args()
    if args.runs < 2 or min(args.hash, args.depth, args.threads, args.nodes) <= 0:
        parser.error("use at least two runs and positive limits")

    exe = args.exe.resolve(strict=True)
    # Set options only once. Reapplying Hash or Threads can reset the TT.
    commands = [
        "uci",
        f"setoption name Threads value {args.threads}",
        f"setoption name Hash value {args.hash}",
        "setoption name Cyclone WDL Path value <empty>",
        "setoption name Cyclone Distance Path value <empty>",
        "setoption name Cyclone Distance Type value Off",
        "setoption name Cyclone WDL Internal Mode value Off",
        "setoption name Cyclone EGTB Fast Move value false",
        "isready",
    ]
    for _ in range(args.runs):
        commands.extend([f"position fen {FEN}", f"go depth {args.depth} nodes {args.nodes}", "wait"])
    commands.append("quit")
    proc = subprocess.run(
        [str(exe)], cwd=exe.parent, input="\n".join(commands) + "\n",
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8",
        errors="replace", timeout=120, check=True,
    )

    counts = []
    last_info = None
    for line in proc.stdout.splitlines():
        if line.startswith(("No such option", "Unknown command", "info string ERROR")):
            parser.exit(1, line + "\n")
        if line.startswith("info depth "):
            fields = line.split()
            if int(fields[fields.index("tbhits") + 1]):
                parser.exit(1, "Unexpected tablebase hit\n")
            last_info = fields
        elif line.startswith("bestmove "):
            if not last_info or not re.fullmatch("[a-i][0-9][a-i][0-9]", line.split()[1]):
                parser.exit(1, "Missing analysis or invalid bestmove\n")
            depth = int(last_info[2])
            nodes = int(last_info[last_info.index("nodes") + 1])
            if depth != args.depth or not 0 < nodes < args.nodes:
                parser.exit(1, f"Run {len(counts) + 1} reached depth {depth} in {nodes} nodes\n")
            counts.append(nodes)
            last_info = None
    if len(counts) != args.runs:
        parser.exit(1, f"Expected {args.runs} searches, got {len(counts)}\n")
    print(f"PASS: {len(counts)} searches at depth {args.depth}, "
          f"first {counts[0]} nodes, largest repeat {max(counts[1:])} nodes")


if __name__ == "__main__":
    main()
