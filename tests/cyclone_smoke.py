"""Run native UCI, NNUE and Cyclone regression checks against the local fixtures.

The executable must have pikafish.nnue and the workspace pikafish.ini next to it.
The INI must reference KBBCCKAABN.lzw, KABCPKAABB.lzdtm and KRPKR.lzdtm.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile


WDL = "2bak4/4a3n/9/9/9/2B5C/9/9/9/C1B1K4 w - - 0 1"
WDL_FLIPPED = "c1b1k4/9/9/9/2b5c/9/9/9/4A3N/2BAK4 b - - 0 1"
WDL_ENTRY = "2bak1P2/4a3n/9/9/9/2B5C/9/9/9/C1B1K4 b - - 0 1"
DTM = "2bakab2/9/9/9/9/P8/9/1C7/9/2BA1K3 w - - 0 1"
DTM_CHECK = "9/5k3/9/7R1/1P7/9/9/9/4K4/8r b - - 0 2"
CHECK_CYCLE = "i0i1 e1e0 i1i0 e0e1"
DTM_CHASE = "3k5/r8/9/1P7/9/9/7R1/9/9/5K3 b - - 0 1"
CHASE_CYCLE = "a8b8 b6a6 b8a8 a6b6"
DTM_DRAW = "5k3/7R1/9/5r3/6P2/9/9/9/4K4/9 b - - 0 1"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--arch", help="expected native dispatcher selection")
    args = parser.parse_args()
    commands = [
        "uci",
        "isready",
        "compiler",
        "setoption name Threads value 2",
        "position startpos",
        "go perft 3",
        f"fen {WDL}",
        "egtbprobe",
        f"fen {WDL_FLIPPED}",
        "egtbprobe",
        # A differently cased enum value must select the same catalog.
        "setoption name Cyclone Distance Type value dtm",
        "setoption name Cyclone EGTB Fast Move value false",
        f"position fen {DTM}",
        "egtbprobe",
        "setoption name UCI_ShowWDL value true",
        "go depth 5",
        "wait",
        # The forced capture is resolved by automatic root probing. With all
        # moves allowed, partial coverage still lets internal WDL probe it.
        "setoption name Threads value 1",
        "setoption name Cyclone WDL Debug Stats value true",
        "setoption name Cyclone WDL Probe Depth value 0",
        "setoption name Cyclone WDL Internal Mode value ExactOutcome",
        f"position fen {WDL_ENTRY}",
        "go depth 5 searchmoves i8g9",
        "wait",
        "go depth 5",
        "wait",
        "setoption name Cyclone EGTB Fast Move value true",
        "setoption name Cyclone EGTB Fast PV Plies value 5",
        f"position fen {DTM_CHECK}",
        "go depth 5",
        "wait",
        f"position fen {DTM_CHECK} moves {CHECK_CYCLE}",
        "go depth 5",
        "wait",
        "setoption name Cyclone EGTB Fast Move value false",
        "go depth 5",
        "wait",
        "setoption name Cyclone EGTB Fast PV Plies value 0",
        "setoption name Cyclone EGTB Fast Move value true",
        f"position fen {DTM}",
        "go depth 5",
        "wait",
        f"position fen {DTM_CHASE} moves a8d8",
        "go depth 5",
        "wait",
        f"position fen {DTM_CHASE}",
        "go depth 5 searchmoves a8b8 a8d8",
        "wait",
        f"position fen {DTM_CHASE} moves {CHASE_CYCLE}",
        "go depth 5 searchmoves a8b8 a8d8",
        "wait",
        "setoption name Cyclone EGTB Fast Move value false",
        "go depth 5 searchmoves a8b8 a8d8",
        "wait",
        f"position fen {DTM_DRAW}",
        "go depth 5",
        "wait",
        "setoption name Cyclone EGTB Fast Move value true",
        "go depth 5",
        "wait",
        "quit",
    ]
    # Use a different working directory, as a GUI can do when launching the engine.
    with tempfile.TemporaryDirectory() as cwd:
        result = subprocess.run(
            [str(args.exe.resolve())],
            cwd=cwd,
            input="\n".join(commands) + "\n",
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            encoding="utf-8",
            errors="replace",
            timeout=90,
            check=False,
        )
    output = result.stdout
    checks = {
        "clean process exit": result.returncode == 0,
        "UCI handshake": "uciok" in output and "readyok" in output,
        "advertised defaults": (
            "option name Cyclone WDL Internal Mode type combo default SoftEval var Off "
            "var SoftEval var Cutoff var ExactOutcome" in output
        ),
        "INI and both catalogs loaded": (
            re.search(r"loaded \d+ option\(s\) from .*pikafish\.ini", output) is not None
            and re.search(r"[1-9]\d* WDL table\(s\), [1-9]\d* distance table\(s\) loaded", output)
            is not None
        ),
        "startpos perft 3": "Nodes searched: 79666" in output,
        "matching WDL with color/rank flip": (
            output.count("Direct WDL: Win") == 2
            and output.count("Root WDL coverage: complete (win=28 draw=1 loss=0 miss=0)") == 2
        ),
        "DTM probe and root ranking": (
            "Direct DTM: Win loop=0 distance=76" in output
            and "Cyclone EGTB DTM win distance 75 moves b2e2" in output
        ),
        "DTM PV breaks the unilateral checking cycle": (
            f" pv {CHECK_CYCLE} i0f0\n" in output
        ),
        "DTM avoids repeated checking in fast move and search": (
            output.count("Cyclone EGTB DTM loss distance 25 moves i0f0\n") == 2
            and len(re.findall(r"^bestmove i0f0(?: |$)", output, re.M)) == 2
        ),
        "DTM avoids repeated chasing in fast move and search": (
            output.count("Cyclone EGTB DTM loss distance 8 moves a8b8\n") == 1
            and output.count("Cyclone EGTB DTM loss distance 2 moves a8d8\n") == 2
            and len(re.findall(r"^bestmove a8d8(?: |$)", output, re.M)) == 2
        ),
        "DTM mate distances in fast move and search": (
            re.search(r"^info depth 1 .* score mate 38 wdl 1000 0 0 nodes 0 .* pv b2e2$",
                      output, re.M) is not None
            and re.search(r"^info depth 5 .* score mate 38 wdl 1000 0 0 .* pv b2e2(?: |$)",
                          output, re.M) is not None
            and re.search(r"^info depth 1 .* score mate 1 wdl 1000 0 0 nodes 0 .* pv h3h9$",
                          output, re.M) is not None
            and re.search(r"^info depth 1 .* score mate -4 wdl 0 0 1000 nodes 0 .* pv a8b8$",
                          output, re.M) is not None
            and re.search(r"^info depth 5 .* score mate -1 wdl 0 0 1000 .* pv a8d8(?: |$)",
                          output, re.M) is not None
        ),
        "DTM draws score exactly zero in fast move and search": (
            re.search(r"^info depth 1 .* score cp 0 wdl 0 1000 0 nodes 0 .* pv f6e6$", output, re.M)
            is not None
            and re.search(r"^info depth 5 .* score cp 0 wdl 0 1000 0 .* pv f6e6(?: |$)", output, re.M)
            is not None
        ),
        "root probing is automatic and has no option": (
            not re.search(r"^option name Cyclone WDL Root (?:Probe|Policy)\b", output, re.M)
            and "cyclone_wdl root=complete internal=off" in output
            and "bestmove i8g9" in output
        ),
        "internal WDL hit after a capture": (
            re.search(r"cyclone_wdl root=partial internal=exact .*\bhits=[1-9]\d*", output)
            is not None
        ),
        "NNUE and bestmove": "NNUE evaluation using" in output and "bestmove b2e2" in output,
    }
    arch = re.search(r"Compilation architecture\s*:\s*(\S+)", output)
    checks["native dispatcher"] = arch is not None and (args.arch is None or arch[1] == args.arch)
    failed = [key for key, passes in checks.items() if not passes]
    if failed:
        print(output)
        parser.exit(1, "Failed: " + ", ".join(failed) + "\n")
    print(f"PASS: {len(checks)} checks, host architecture {arch[1]}")


if __name__ == "__main__":
    main()
