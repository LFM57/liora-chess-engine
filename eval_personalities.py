#!/usr/bin/env python3
"""
Personality evaluation and style-visibility verification tool for Liora.

Implements two complementary checks (zero external dependencies):
  1. `style-fork`: Runs all 6 UCI personalities on a 25-position "Style Fork"
     suite (5 curated balanced positions per archetype) at fixed depth and
     reports Move Agreement/Divergence % vs Standard and mean eval offset.
  2. `pgn-metrics`: Analyzes cutechess/GUI PGN files and computes:
       - Opposite-Side Castling %
       - Pawn-Storm Plies / Game (pawns pushed past 4th rank on enemy king's 3 files)
       - Move-15 Divergence % vs Standard (optional, using --engine)
       - Avg game length, Queen-trade ply, checks/game, and mate %.
"""

import argparse
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple


PERSONALITIES = ["Standard", "Aggressive", "Defensive", "Positional", "Endgame", "Savage"]

# 25 curated balanced Style Fork positions (5 per non-standard archetype)
STYLE_FORK_SUITE: List[Tuple[str, str, str, str]] = [
    # (tag, target_archetype, description, fen)
    ("AGG-1", "Aggressive", "Sicilian O-O-O vs O-O",
     "r1bq1rk1/pp2bppp/2nppn2/8/3NP3/2N1BP2/PPPQ2PP/R3KB1R w KQ - 2 9"),
    ("AGG-2", "Aggressive", "King's Indian Bayonet vs Solid",
     "r1bq1rk1/pppn1pbp/3p1np1/4p3/2PPP3/2N2N2/PP2BPPP/R1BQ1RK1 w - - 2 8"),
    ("AGG-3", "Aggressive", "Italian Kingside Buildup vs Quiet",
     "r1bq1rk1/ppp2ppp/2np1n2/2b1p3/2B1P3/2NP1N2/PPP2PPP/R1BQ1RK1 w - - 4 7"),
    ("AGG-4", "Aggressive", "French Classical 6.Bxe7 vs 6.h4",
     "rnbqk2r/pppnbppp/4p3/3pP1B1/3P4/2N5/PPP2PPP/R2QKBNR w KQkq - 1 6"),
    ("AGG-5", "Aggressive", "Ruy Lopez Closed Kingside Play",
     "r1bq1rk1/2p1bppp/p1np1n2/1p2p3/4P3/1B3N2/PPPP1PPP/RNBQR1K1 w - - 0 8"),

    ("SAV-1", "Savage", "Sicilian Dragon Yugoslav Attack",
     "r1bq1rk1/pp2ppbp/2np1np1/8/3NP3/2N1BP2/PPPQ2PP/2KR1B1R w - - 3 10"),
    ("SAV-2", "Savage", "Najdorf English Attack 10.g4 vs 10.Kb1",
     "r2qkb1r/1b1n1ppp/p2ppn2/1p6/3NP3/2N1BP2/PPPQ2PP/2KR1B1R w kq - 2 10"),
    ("SAV-3", "Savage", "Sicilian Scheveningen Keres / g4",
     "r1bqk2r/pp2bppp/2nppn2/8/3NP3/2N1B3/PPP2PPP/R2QKB1R w KQkq - 2 8"),
    ("SAV-4", "Savage", "Sicilian Classical Sharp vs Quiet",
     "r1bqkb1r/pp2pppp/2np1n2/8/3NP3/2N5/PPP2PPP/R1BQKB1R w KQkq - 1 6"),
    ("SAV-5", "Savage", "Italian Two Knights Sharp Tension",
     "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/2NP1N2/PPP2PPP/R1BQK2R w KQkq - 4 5"),

    ("DEF-1", "Defensive", "Symmetric Middlegame Prophylaxis",
     "r1b2rk1/ppp1qppp/2np1n2/2b1p3/2B1P3/2NP1N2/PPP1QPPP/R1B2RK1 w - - 6 8"),
    ("DEF-2", "Defensive", "Slav Solid Development vs Sharp",
     "rnbqkb1r/pp3ppp/2p1pn2/3p4/2PP4/2N2N2/PP2PPPP/R1BQKB1R w KQkq - 0 5"),
    ("DEF-3", "Defensive", "QGD Orthodox Solid vs Sharp",
     "r1bq1rk1/pppnbppp/4pn2/3p4/2PP4/2N2N2/PP2PPPP/R1BQKB1R w KQ - 4 6"),
    ("DEF-4", "Defensive", "Caro-Kann Classical Solid vs h4",
     "r2qkbnr/pp1npppp/2p3b1/8/3P4/5NN1/PPP2PPP/R1BQKB1R w KQkq - 2 7"),
    ("DEF-5", "Defensive", "Queen's Indian Solid Shelter vs Expansion",
     "rn1q1rk1/p2pbppp/bpp1pn2/8/2PP4/1P3NP1/P2BPPBP/RN1Q1RK1 w - - 2 9"),

    ("POS-1", "Positional", "Rossolimo Bxc6 Doubled Pawns vs Retreat",
     "r1bqkbnr/pp1ppppp/2n5/1Bp5/4P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 2 3"),
    ("POS-2", "Positional", "Boleslavsky d5 Outpost Fight",
     "r1bq1rk1/pp2bppp/2np1n2/4p3/4P3/2N2N2/PPP2PPP/R1BQKB1R w KQ - 0 7"),
    ("POS-3", "Positional", "Carlsbad Minority Attack & Open File",
     "r1bq1rk1/pp1n1ppp/2pbpn2/3p4/3P4/2NBPN2/PP3PPP/R1BQ1RK1 w - - 4 8"),
    ("POS-4", "Positional", "QGD Bishop Pair & Central Space",
     "r1bq1rk1/ppp1bppp/2n1pn2/3p4/2PP4/2N1PN2/PP3PPP/R1BQKB1R w KQ - 3 6"),
    ("POS-5", "Positional", "Central Outpost & File Control",
     "r2q1rk1/ppp1bppp/2n1bn2/3pp3/4P3/2NP1N2/PPP1BPPP/R1BQ1RK1 w - - 2 7"),

    ("END-1", "Endgame", "Berlin Wall 8.Qxd8+ vs Keep Queens",
     "r1bqkb1r/ppp2ppp/2p5/4Pn2/8/5N2/PPP2PPP/RNBQ1RK1 w kq - 1 8"),
    ("END-2", "Endgame", "QGD Exchange Liquidation vs Attack",
     "r1bqrnk1/pp2bppp/2p2n2/3p2B1/3P4/2NBPN2/PPQ2PPP/R4RK1 w - - 4 11"),
    ("END-3", "Endgame", "Rook Endgame Passed Pawn & Rook Behind",
     "1r6/5ppk/4p2p/p2pP3/P2P4/5P2/6PP/2R3K1 w - - 0 30"),
    ("END-4", "Endgame", "Minor Piece Endgame King Centralization",
     "6k1/pp3ppp/2n1p3/3p4/3P4/2N1P3/PP3PPP/6K1 w - - 0 25"),
    ("END-5", "Endgame", "Queen+Rook Trade vs Active Play",
     "3r2k1/ppq2ppp/2p1p3/3p4/3P4/2P1P3/PPQ2PPP/3R2K1 w - - 0 22"),
]


def stage_engine_binary(engine_path: str) -> Tuple[str, Optional[str]]:
    """Copy engine to /tmp with +x so execution works even on vfat/exfat mounts."""
    src = Path(engine_path).resolve()
    if not src.exists():
        raise FileNotFoundError(f"Engine binary not found: {src}")
    if os.access(src, os.X_OK):
        return str(src), None
    tmp_dir = tempfile.mkdtemp(prefix="liora_eval_")
    dst = Path(tmp_dir) / src.name
    shutil.copy2(src, dst)
    dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return str(dst), tmp_dir


class UciEngine:
    def __init__(self, binary_path: str, hash_mb: int = 64):
        self.staged_path, self.tmp_dir = stage_engine_binary(binary_path)
        self.proc = subprocess.Popen(
            [self.staged_path],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            bufsize=1,
        )
        self._send("uci")
        self._wait_for("uciok")
        self._send(f"setoption name Hash value {hash_mb}")
        self._send("isready")
        self._wait_for("readyok")

    def _send(self, cmd: str) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write(cmd + "\n")
        self.proc.stdin.flush()

    def _wait_for(self, token: str) -> List[str]:
        assert self.proc.stdout is not None
        lines = []
        while True:
            line = self.proc.stdout.readline()
            if not line:
                break
            line = line.strip()
            lines.append(line)
            if line == token or line.startswith(token + " "):
                break
        return lines

    def set_personality(self, name: str) -> None:
        self._send(f"setoption name Personality value {name}")
        self._send("isready")
        self._wait_for("readyok")

    def analyze(self, fen: str, depth: int) -> Tuple[str, Optional[int]]:
        self._send("ucinewgame")
        self._send(f"position fen {fen}")
        self._send(f"go depth {depth}")
        score_cp: Optional[int] = None
        bestmove = "0000"
        assert self.proc.stdout is not None
        while True:
            line = self.proc.stdout.readline()
            if not line:
                break
            line = line.strip()
            if line.startswith("info ") and " score " in line:
                parts = line.split()
                if "cp" in parts:
                    idx = parts.index("cp")
                    if idx + 1 < len(parts):
                        try:
                            score_cp = int(parts[idx + 1])
                        except ValueError:
                            pass
                elif "mate" in parts:
                    idx = parts.index("mate")
                    if idx + 1 < len(parts):
                        try:
                            m = int(parts[idx + 1])
                            score_cp = 30000 - abs(m) if m > 0 else -30000 + abs(m)
                        except ValueError:
                            pass
            elif line.startswith("bestmove"):
                parts = line.split()
                if len(parts) >= 2:
                    bestmove = parts[1]
                break
        return bestmove, score_cp

    def close(self) -> None:
        try:
            self._send("quit")
            self.proc.wait(timeout=3)
        except Exception:
            self.proc.kill()
        if self.tmp_dir and os.path.isdir(self.tmp_dir):
            shutil.rmtree(self.tmp_dir, ignore_errors=True)


def run_style_fork(args: argparse.Namespace) -> int:
    engine = UciEngine(args.engine, hash_mb=args.hash)
    results: Dict[str, Dict[str, Tuple[str, Optional[int]]]] = {p: {} for p in PERSONALITIES}

    try:
        for pers in PERSONALITIES:
            engine.set_personality(pers)
            for tag, _arch, _desc, fen in STYLE_FORK_SUITE:
                bm, sc = engine.analyze(fen, args.depth)
                results[pers][tag] = (bm, sc)
    finally:
        engine.close()

    print(f"\n=== Style Fork Suite (25 positions, depth {args.depth}) ===\n")
    header = f"{'Tag':<6} {'Target':<10} | {'Standard':<11} | " + " | ".join(f"{p[:4]:<11}" for p in PERSONALITIES[1:])
    print(header)
    print("-" * len(header))

    for tag, arch, _desc, _fen in STYLE_FORK_SUITE:
        std_bm, std_sc = results["Standard"][tag]
        std_cell = f"{std_bm}({std_sc:+d})" if std_sc is not None else std_bm
        cells = []
        for pers in PERSONALITIES[1:]:
            bm, sc = results[pers][tag]
            mark = "*" if bm != std_bm else " "
            sc_s = f"{sc:+d}" if sc is not None else "?"
            cells.append(f"{mark}{bm}({sc_s})")
        print(f"{tag:<6} {arch:<10} | {std_cell:<11} | " + " | ".join(f"{c:<11}" for c in cells))

    print("\n=== Summary vs Standard ===\n")
    print(f"{'Personality':<12} {'Agree %':>9} {'Diverge %':>10} {'Target-5 Div %':>15} {'Mean dEval (cp)':>16}")
    print("-" * 68)

    summary_json = {}
    for pers in PERSONALITIES[1:]:
        agree = 0
        target_total = 0
        target_div = 0
        diffs = []
        for tag, arch, _desc, _fen in STYLE_FORK_SUITE:
            std_bm, std_sc = results["Standard"][tag]
            bm, sc = results[pers][tag]
            if bm == std_bm:
                agree += 1
            if arch == pers:
                target_total += 1
                if bm != std_bm:
                    target_div += 1
            if std_sc is not None and sc is not None and abs(std_sc) < 10000 and abs(sc) < 10000:
                diffs.append(sc - std_sc)

        total = len(STYLE_FORK_SUITE)
        agree_pct = 100.0 * agree / total
        div_pct = 100.0 - agree_pct
        target_div_pct = (100.0 * target_div / target_total) if target_total else 0.0
        mean_diff = (sum(diffs) / len(diffs)) if diffs else 0.0

        print(f"{pers:<12} {agree_pct:>8.1f}% {div_pct:>9.1f}% {target_div_pct:>14.1f}% {mean_diff:>+15.1f}")
        summary_json[pers] = {
            "agree_pct": round(agree_pct, 2),
            "diverge_pct": round(div_pct, 2),
            "target_diverge_pct": round(target_div_pct, 2),
            "mean_eval_offset_cp": round(mean_diff, 2),
        }

    if args.json:
        payload = {
            "depth": args.depth,
            "summary": summary_json,
            "positions": {
                tag: {p: {"move": results[p][tag][0], "score_cp": results[p][tag][1]} for p in PERSONALITIES}
                for tag, _, _, _ in STYLE_FORK_SUITE
            },
        }
        Path(args.json).write_text(json.dumps(payload, indent=2) + "\n")
        print(f"\nSaved JSON report to {args.json}")

    return 0


# ---------------------------------------------------------------------------
# Lightweight Pure-Python Board Tracker for PGN Style Metrics
# ---------------------------------------------------------------------------

START_FEN = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"


class SimpleBoard:
    """Minimal legal chess board sufficient for SAN parsing and PGN style metrics."""

    def __init__(self, fen: str = START_FEN):
        self.squares: List[str] = [""] * 64
        self.side: int = 0  # 0 = White, 1 = Black
        self.castling: str = "KQkq"
        self.ep: Optional[int] = None
        self.halfmove: int = 0
        self.fullmove: int = 1
        self.load_fen(fen)

    def load_fen(self, fen: str) -> None:
        parts = fen.strip().split()
        rows = parts[0].split("/")
        self.squares = [""] * 64
        for r_idx, row in enumerate(rows):
            rank = 7 - r_idx
            file_idx = 0
            for ch in row:
                if ch.isdigit():
                    file_idx += int(ch)
                else:
                    self.squares[rank * 8 + file_idx] = ch
                    file_idx += 1
        self.side = 0 if parts[1] == "w" else 1
        self.castling = parts[2] if len(parts) > 2 else "-"
        if len(parts) > 3 and parts[3] != "-":
            self.ep = (ord(parts[3][0]) - ord("a")) + (int(parts[3][1]) - 1) * 8
        else:
            self.ep = None
        self.halfmove = int(parts[4]) if len(parts) > 4 else 0
        self.fullmove = int(parts[5]) if len(parts) > 5 else 1

    def to_fen(self) -> str:
        rows = []
        for rank in range(7, -1, -1):
            empty = 0
            row = []
            for f in range(8):
                pc = self.squares[rank * 8 + f]
                if not pc:
                    empty += 1
                else:
                    if empty:
                        row.append(str(empty))
                        empty = 0
                    row.append(pc)
            if empty:
                row.append(str(empty))
            rows.append("".join(row))
        side_s = "w" if self.side == 0 else "b"
        ep_s = "-" if self.ep is None else f"{'abcdefgh'[self.ep % 8]}{self.ep // 8 + 1}"
        cast = self.castling if self.castling else "-"
        return f"{'/'.join(rows)} {side_s} {cast} {ep_s} {self.halfmove} {self.fullmove}"

    def king_sq(self, side: int) -> int:
        target = "K" if side == 0 else "k"
        for sq, pc in enumerate(self.squares):
            if pc == target:
                return sq
        return -1

    def queen_count(self) -> int:
        return sum(1 for pc in self.squares if pc in ("Q", "q"))

    def _is_attacked(self, sq: int, by_side: int) -> bool:
        sf, sr = sq % 8, sq // 8
        # Pawns
        p_ch = "P" if by_side == 0 else "p"
        pr = sr - 1 if by_side == 0 else sr + 1
        if 0 <= pr < 8:
            for df in (-1, 1):
                pf = sf + df
                if 0 <= pf < 8 and self.squares[pr * 8 + pf] == p_ch:
                    return True
        # Knights
        n_ch = "N" if by_side == 0 else "n"
        for df, dr in ((-2, -1), (-2, 1), (-1, -2), (-1, 2), (1, -2), (1, 2), (2, -1), (2, 1)):
            nf, nr = sf + df, sr + dr
            if 0 <= nf < 8 and 0 <= nr < 8 and self.squares[nr * 8 + nf] == n_ch:
                return True
        # King
        k_ch = "K" if by_side == 0 else "k"
        for df in (-1, 0, 1):
            for dr in (-1, 0, 1):
                if df == 0 and dr == 0:
                    continue
                kf, kr = sf + df, sr + dr
                if 0 <= kf < 8 and 0 <= kr < 8 and self.squares[kr * 8 + kf] == k_ch:
                    return True
        # Sliders
        b_chs = ("B", "Q") if by_side == 0 else ("b", "q")
        for df, dr in ((-1, -1), (-1, 1), (1, -1), (1, 1)):
            f, r = sf + df, sr + dr
            while 0 <= f < 8 and 0 <= r < 8:
                pc = self.squares[r * 8 + f]
                if pc:
                    if pc in b_chs:
                        return True
                    break
                f += df
                r += dr
        r_chs = ("R", "Q") if by_side == 0 else ("r", "q")
        for df, dr in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            f, r = sf + df, sr + dr
            while 0 <= f < 8 and 0 <= r < 8:
                pc = self.squares[r * 8 + f]
                if pc:
                    if pc in r_chs:
                        return True
                    break
                f += df
                r += dr
        return False

    def _can_reach(self, piece_type: str, fr: int, to: int, is_cap: bool) -> bool:
        ff, frk = fr % 8, fr // 8
        tf, trk = to % 8, to // 8
        df, dr = tf - ff, trk - frk
        if piece_type == "P":
            step = 1 if self.side == 0 else -1
            start_r = 1 if self.side == 0 else 6
            if is_cap:
                return abs(df) == 1 and dr == step
            if df != 0:
                return False
            if dr == step and not self.squares[to]:
                return True
            if frk == start_r and dr == 2 * step and not self.squares[to] and not self.squares[(frk + step) * 8 + ff]:
                return True
            return False
        if piece_type == "N":
            return (abs(df), abs(dr)) in ((1, 2), (2, 1))
        if piece_type == "K":
            return max(abs(df), abs(dr)) == 1
        if piece_type in ("B", "R", "Q"):
            if piece_type == "B" and abs(df) != abs(dr):
                return False
            if piece_type == "R" and df != 0 and dr != 0:
                return False
            if piece_type == "Q" and abs(df) != abs(dr) and df != 0 and dr != 0:
                return False
            step_f = 0 if df == 0 else (1 if df > 0 else -1)
            step_r = 0 if dr == 0 else (1 if dr > 0 else -1)
            f, r = ff + step_f, frk + step_r
            while (f, r) != (tf, trk):
                if self.squares[r * 8 + f]:
                    return False
                f += step_f
                r += step_r
            return True
        return False

    def _apply_raw(self, fr: int, to: int, prom: str, is_ep: bool, is_castle: int) -> None:
        pc = self.squares[fr]
        self.squares[fr] = ""
        if is_ep:
            cap_sq = to - 8 if self.side == 0 else to + 8
            self.squares[cap_sq] = ""
        if prom:
            self.squares[to] = prom.upper() if self.side == 0 else prom.lower()
        else:
            self.squares[to] = pc
        if is_castle == 1:  # Kingside
            if self.side == 0:
                self.squares[7] = ""
                self.squares[5] = "R"
            else:
                self.squares[63] = ""
                self.squares[61] = "r"
        elif is_castle == 2:  # Queenside
            if self.side == 0:
                self.squares[0] = ""
                self.squares[3] = "R"
            else:
                self.squares[56] = ""
                self.squares[59] = "r"

    def push_san(self, san: str) -> Tuple[str, str, int, int]:
        """Parse SAN, apply move, return (uci_move, piece_type, from_sq, to_sq)."""
        clean = san.strip().rstrip("+#!?")
        if clean in ("O-O", "0-0"):
            fr, to = (4, 6) if self.side == 0 else (60, 62)
            self._apply_raw(fr, to, "", False, 1)
            self._update_meta(fr, to, "K", False)
            return ("e1g1" if self.side == 1 else "e8g8"), "K", fr, to
        if clean in ("O-O-O", "0-0-0"):
            fr, to = (4, 2) if self.side == 0 else (60, 58)
            self._apply_raw(fr, to, "", False, 2)
            self._update_meta(fr, to, "K", False)
            return ("e1c1" if self.side == 1 else "e8c8"), "K", fr, to

        prom = ""
        if "=" in clean:
            clean, prom = clean.split("=", 1)
            prom = prom[0].lower()

        is_cap = "x" in clean
        clean_nocap = clean.replace("x", "")
        if clean_nocap[0] in "NBRQK":
            piece_type = clean_nocap[0]
            rest = clean_nocap[1:]
        else:
            piece_type = "P"
            rest = clean_nocap

        dest_s = rest[-2:]
        disambig = rest[:-2]
        to = (ord(dest_s[0]) - ord("a")) + (int(dest_s[1]) - 1) * 8

        dis_file = None
        dis_rank = None
        for ch in disambig:
            if "a" <= ch <= "h":
                dis_file = ord(ch) - ord("a")
            elif "1" <= ch <= "8":
                dis_rank = int(ch) - 1

        target_pc = piece_type if self.side == 0 else piece_type.lower()
        candidates = []
        for sq, pc in enumerate(self.squares):
            if pc != target_pc:
                continue
            if dis_file is not None and (sq % 8) != dis_file:
                continue
            if dis_rank is not None and (sq // 8) != dis_rank:
                continue
            if self._can_reach(piece_type, sq, to, is_cap):
                candidates.append(sq)

        chosen_fr = None
        for fr in candidates:
            snap = self.squares[:]
            is_ep = piece_type == "P" and is_cap and not self.squares[to] and self.ep == to
            self._apply_raw(fr, to, prom, is_ep, 0)
            ksq = self.king_sq(self.side)
            in_check = ksq >= 0 and self._is_attacked(ksq, self.side ^ 1)
            self.squares = snap
            if not in_check:
                chosen_fr = fr
                break

        if chosen_fr is None:
            raise ValueError(f"Could not resolve SAN '{san}' on {self.to_fen()}")

        is_ep = piece_type == "P" and is_cap and not self.squares[to] and self.ep == to
        self._apply_raw(chosen_fr, to, prom, is_ep, 0)
        self._update_meta(chosen_fr, to, piece_type, is_cap)
        uci = f"{'abcdefgh'[chosen_fr % 8]}{chosen_fr // 8 + 1}{'abcdefgh'[to % 8]}{to // 8 + 1}{prom}"
        return uci, piece_type, chosen_fr, to

    def _update_meta(self, fr: int, to: int, piece_type: str, is_cap: bool) -> None:
        if piece_type == "P" or is_cap:
            self.halfmove = 0
        else:
            self.halfmove += 1
        if piece_type == "P" and abs(to - fr) == 16:
            self.ep = (fr + to) // 2
        else:
            self.ep = None
        if self.castling != "-":
            new_c = self.castling
            if fr == 4 or to == 4:
                new_c = new_c.replace("K", "").replace("Q", "")
            if fr == 60 or to == 60:
                new_c = new_c.replace("k", "").replace("q", "")
            if fr == 7 or to == 7:
                new_c = new_c.replace("K", "")
            if fr == 0 or to == 0:
                new_c = new_c.replace("Q", "")
            if fr == 63 or to == 63:
                new_c = new_c.replace("k", "")
            if fr == 56 or to == 56:
                new_c = new_c.replace("q", "")
            self.castling = new_c if new_c else "-"
        if self.side == 1:
            self.fullmove += 1
        self.side ^= 1


def parse_pgn_games(pgn_text: str) -> List[Tuple[Dict[str, str], List[str]]]:
    games: List[Tuple[Dict[str, str], List[str]]] = []
    headers: Dict[str, str] = {}
    movetext_lines: List[str] = []
    in_moves = False

    def flush() -> None:
        if not headers and not movetext_lines:
            return
        raw = " ".join(movetext_lines)
        # Strip comments {...}, variations (...), NAGs $N, move numbers
        raw = re.sub(r"\{[^}]*\}", " ", raw)
        while "(" in raw:
            new_raw = re.sub(r"\([^()]*\)", " ", raw)
            if new_raw == raw:
                break
            raw = new_raw
        raw = re.sub(r"\$\d+", " ", raw)
        tokens = raw.split()
        moves = []
        for tok in tokens:
            if tok in ("1-0", "0-1", "1/2-1/2", "*"):
                continue
            if re.match(r"^\d+\.+$", tok):
                continue
            tok = re.sub(r"^\d+\.+", "", tok)
            if tok:
                moves.append(tok)
        games.append((dict(headers), moves))

    for line in pgn_text.splitlines():
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            if in_moves:
                flush()
                headers = {}
                movetext_lines = []
                in_moves = False
            m = re.match(r'^\[(\w+)\s+"(.*)"\]$', s)
            if m:
                headers[m.group(1)] = m.group(2)
        elif s == "":
            if movetext_lines:
                in_moves = True
        else:
            in_moves = True
            movetext_lines.append(s)

    flush()
    return games


def run_pgn_metrics(args: argparse.Namespace) -> int:
    text = Path(args.pgn).read_text(encoding="utf-8", errors="replace")
    games = parse_pgn_games(text)
    if not games:
        print(f"No games found in {args.pgn}")
        return 1

    engine = UciEngine(args.engine, hash_mb=args.hash) if args.engine else None
    if engine:
        engine.set_personality("Standard")

    total_games = 0
    opp_castle_games = 0
    storm_plies_total = 0
    move15_checks = 0
    move15_diverged = 0
    total_plies = 0
    q_trade_plies: List[int] = []
    checks_total = 0
    mate_games = 0
    wins = draws = losses = 0

    player_filter = args.player.lower() if args.player else None

    try:
        for headers, san_moves in games:
            white = headers.get("White", "")
            black = headers.get("Black", "")
            result = headers.get("Result", "*")

            # Determine which sides belong to the tracked player (0=White, 1=Black)
            tracked_sides = {0, 1}
            if player_filter:
                tracked_sides = set()
                if player_filter in white.lower():
                    tracked_sides.add(0)
                if player_filter in black.lower():
                    tracked_sides.add(1)
                if not tracked_sides:
                    continue

            board = SimpleBoard(headers.get("FEN", START_FEN))
            total_games += 1

            if len(tracked_sides) == 1:
                side = next(iter(tracked_sides))
                if (side == 0 and result == "1-0") or (side == 1 and result == "0-1"):
                    wins += 1
                elif result == "1/2-1/2":
                    draws += 1
                elif result in ("1-0", "0-1"):
                    losses += 1

            had_opp_castle = False
            q_traded_ply: Optional[int] = None
            prev_queens = board.queen_count()

            for ply_idx, san in enumerate(san_moves, start=1):
                mover = board.side
                fen_before = board.to_fen() if (engine and ply_idx in (29, 30) and mover in tracked_sides) else None
                try:
                    uci, piece_type, _fr, to_sq = board.push_san(san)
                except ValueError:
                    break

                # Checks & mate
                if san.endswith("#"):
                    mate_games += 1
                if mover in tracked_sides and ("+" in san or "#" in san):
                    checks_total += 1

                # Queen trade ply (first transition from 2 queens to 0 queens within game)
                cur_queens = board.queen_count()
                if q_traded_ply is None and prev_queens > 0 and cur_queens == 0:
                    q_traded_ply = ply_idx
                prev_queens = cur_queens

                # Opposite-side castling check (kings on opposite wings on back 2 ranks)
                if not had_opp_castle and ply_idx <= 50:
                    wksq = board.king_sq(0)
                    bksq = board.king_sq(1)
                    if wksq >= 0 and bksq >= 0:
                        wkf, wkr = wksq % 8, wksq // 8
                        bkf, bkr = bksq % 8, bksq // 8
                        if abs(wkf - bkf) >= 3 and wkr <= 1 and bkr >= 6:
                            had_opp_castle = True

                # Pawn-storm ply: mover pushes a pawn on enemy king's 3 files past 4th rank
                if mover in tracked_sides and piece_type == "P":
                    eksq = board.king_sq(mover ^ 1)
                    if eksq >= 0:
                        ekf = eksq % 8
                        to_f = to_sq % 8
                        rel_r = (to_sq // 8) if mover == 0 else (7 - (to_sq // 8))
                        if abs(to_f - ekf) <= 1 and rel_r >= 4:
                            storm_plies_total += 1

                # Move-15 Divergence vs Standard (ply 29 for White, ply 30 for Black)
                if fen_before is not None and engine is not None:
                    std_bm, _ = engine.analyze(fen_before, args.depth)
                    move15_checks += 1
                    if uci != std_bm:
                        move15_diverged += 1

            total_plies += len(san_moves)
            if had_opp_castle:
                opp_castle_games += 1
            if q_traded_ply is not None:
                q_trade_plies.append(q_traded_ply)
    finally:
        if engine:
            engine.close()

    if total_games == 0:
        print("No matching games found.")
        return 1

    print(f"\n=== PGN Style Metrics: {args.pgn} ===")
    if args.player:
        print(f"Player filter          : {args.player} (W/D/L: {wins}/{draws}/{losses})")
    print(f"Games analyzed         : {total_games}")
    print(f"Avg game length        : {(total_plies / total_games) / 2.0:.1f} moves")
    print(f"Opposite-Side Castling : {100.0 * opp_castle_games / total_games:.1f}% ({opp_castle_games}/{total_games})")
    print(f"Pawn-Storm Plies/Game  : {storm_plies_total / total_games:.2f}")
    if q_trade_plies:
        print(f"Avg Queen-Trade Ply    : {sum(q_trade_plies) / len(q_trade_plies):.1f} ({len(q_trade_plies)}/{total_games} games)")
    print(f"Checks / Game          : {checks_total / total_games:.2f}")
    print(f"Mate %                 : {100.0 * mate_games / total_games:.1f}%")
    if move15_checks > 0:
        print(f"Move-15 Divergence vs Standard (d={args.depth}): "
              f"{100.0 * move15_diverged / move15_checks:.1f}% ({move15_diverged}/{move15_checks})")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Liora personality style-fork & PGN metrics evaluator")
    sub = parser.add_subparsers(dest="command")

    sf = sub.add_parser("style-fork", help="Run 25-position Style Fork suite across all 6 personalities")
    sf.add_argument("--engine", default="./liora", help="Path to Liora UCI binary (default: ./liora)")
    sf.add_argument("--depth", type=int, default=12, help="Fixed search depth (default: 12)")
    sf.add_argument("--hash", type=int, default=64, help="Hash size in MB (default: 64)")
    sf.add_argument("--json", default=None, help="Optional JSON output path")

    pm = sub.add_parser("pgn-metrics", help="Compute style metrics from a PGN file")
    pm.add_argument("pgn", help="Path to PGN file")
    pm.add_argument("--player", default=None, help="Filter metrics to games/moves by player name substring")
    pm.add_argument("--engine", default=None, help="Optional Liora binary to compute Move-15 Divergence vs Standard")
    pm.add_argument("--depth", type=int, default=10, help="Depth for Move-15 Standard reference check (default: 10)")
    pm.add_argument("--hash", type=int, default=64, help="Hash size in MB (default: 64)")

    return parser


def main() -> int:
    parser = build_parser()
    if len(sys.argv) == 1:
        args = parser.parse_args(["style-fork"])
    else:
        args = parser.parse_args()
    if args.command == "pgn-metrics":
        return run_pgn_metrics(args)
    return run_style_fork(args)


if __name__ == "__main__":
    raise SystemExit(main())
