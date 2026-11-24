#!/usr/bin/env python3
"""
chd_lookup.py — Online Redump title lookup & compact local cache for MiSTer SuperDock ripper.

Downloads Libretro Redump .dat metadata once per console system via curl/urllib,
compiles a compact TSV index under <script_dir>/cache/<system>.tsv, and resolves
disc serial / track size / internal title to the official Redump game name.
"""

import argparse
import os
import re
import subprocess
import sys
import urllib.request

BASE_URL = "https://raw.githubusercontent.com/libretro/libretro-database/master"

SYSTEM_DATS = {
    "PSX": [
        f"{BASE_URL}/metadat/redump/Sony%20-%20PlayStation.dat",
        f"{BASE_URL}/dat/ps1.idlst",
    ],
    "Saturn": [
        f"{BASE_URL}/metadat/redump/Sega%20-%20Saturn.dat",
    ],
    "MegaCD": [
        f"{BASE_URL}/metadat/redump/Sega%20-%20Mega-CD%20-%20Sega%20CD.dat",
    ],
    "TGFX16-CD": [
        f"{BASE_URL}/metadat/redump/NEC%20-%20PC%20Engine%20CD%20-%20TurboGrafx-CD.dat",
    ],
    "NeoGeo-CD": [
        f"{BASE_URL}/metadat/redump/SNK%20-%20Neo%20Geo%20CD.dat",
    ],
    "3DO": [
        f"{BASE_URL}/metadat/redump/The%203DO%20Company%20-%203DO.dat",
    ],
    "CD-i": [
        f"{BASE_URL}/metadat/redump/Philips%20-%20CD-i.dat",
    ],
}

RE_QUOTED = re.compile(r'"([^"]*)"')
RE_ROM_SIZE = re.compile(r'\bsize\s+(\d+)')
RE_SERIAL = re.compile(r'\bserial\s+"([^"]+)"')
RE_NAME = re.compile(r'^\s*name\s+"([^"]+)"')
RE_IDLIST = re.compile(r'^\s*([A-Za-z0-9_-]+)\s+"([^"]+)"')


def norm_serial(s: str) -> str:
    return re.sub(r"[^A-Z0-9]", "", s.upper())


def norm_title(s: str) -> str:
    # Strip parenthetical region/rev tags and non-alnum for fuzzy fallback
    s = re.sub(r"\([^)]*\)", " ", s)
    return re.sub(r"[^A-Z0-9]", "", s.upper())


def fetch_text(url: str) -> str:
    # Prefer curl on MiSTer Linux (reliable CA bundle + fast)
    try:
        res = subprocess.run(
            ["curl", "-fsSL", "--connect-timeout", "8", "--max-time", "35", url],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        return res.stdout.decode("utf-8", errors="replace")
    except Exception:
        pass
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "mister-chd-accel/1.0"})
        with urllib.request.urlopen(req, timeout=25) as r:
            return r.read().decode("utf-8", errors="replace")
    except Exception:
        return ""


def parse_redump_dat(text: str):
    """Parse ClrMamePro Redump .dat into list of (serials_list, first_size, rom_count, name)."""
    entries = []
    in_game = False
    depth = 0
    cur_name = ""
    cur_serials = []
    cur_first_size = 0
    cur_rom_count = 0

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue

        if not in_game:
            if line.startswith("game (") or line == "game (":
                in_game = True
                depth = line.count("(") - line.count(")")
                cur_name = ""
                cur_serials = []
                cur_first_size = 0
                cur_rom_count = 0
            continue

        depth += line.count("(") - line.count(")")

        if not cur_name and line.startswith("name "):
            m = RE_NAME.match(line)
            if m:
                cur_name = m.group(1).strip()

        if "serial " in line:
            for sm in RE_SERIAL.finditer(line):
                # Some Redump entries list multiple comma/slash-separated serials
                for part in re.split(r"[,;/]", sm.group(1)):
                    ns = norm_serial(part)
                    if ns and ns not in cur_serials:
                        cur_serials.append(ns)

        if line.startswith("rom (") or " rom (" in line:
            cur_rom_count += 1

        if line.startswith("size ") or " size " in line:
            ms = RE_ROM_SIZE.search(line)
            if ms and cur_first_size == 0:
                # Ignore tiny .cue files; take first track binary size (>= 100 KB)
                sz = int(ms.group(1))
                if sz >= 100000:
                    cur_first_size = sz

        if depth <= 0:
            if cur_name:
                entries.append((cur_serials, cur_first_size, cur_rom_count, cur_name))
            in_game = False

    return entries


def parse_idlist(text: str):
    entries = []
    for line in text.splitlines():
        m = RE_IDLIST.match(line)
        if m:
            ns = norm_serial(m.group(1))
            name = m.group(2).strip()
            if ns and name:
                entries.append(([ns], 0, 0, name))
    return entries


def build_cache(system: str, cache_path: str) -> bool:
    urls = SYSTEM_DATS.get(system, [])
    if not urls:
        return False

    all_entries = []
    seen_names = set()
    covered_serials = set()
    for url in urls:
        text = fetch_text(url)
        if not text:
            continue
        is_idlst = url.endswith(".idlst")
        parsed = parse_idlist(text) if is_idlst else parse_redump_dat(text)
        for serials, sz, rcnt, name in parsed:
            if is_idlst and serials and all(s in covered_serials for s in serials):
                continue
            key = (tuple(serials), sz, name)
            if key in seen_names:
                continue
            seen_names.add(key)
            for s in serials:
                covered_serials.add(s)
            all_entries.append((serials, sz, rcnt, name))

    if not all_entries:
        return False

    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    tmp_path = cache_path + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as f:
        for serials, sz, rcnt, name in all_entries:
            s_field = ",".join(serials)
            clean_name = name.replace("\t", " ").replace("\r", "").replace("\n", "")
            f.write(f"{s_field}\t{sz}\t{rcnt}\t{clean_name}\n")
    os.replace(tmp_path, cache_path)
    return True


def load_cache(cache_path: str):
    entries = []
    if not os.path.isfile(cache_path):
        return entries
    with open(cache_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 4:
                continue
            serials = [s for s in parts[0].split(",") if s]
            try:
                sz = int(parts[1])
                rcnt = int(parts[2])
            except ValueError:
                sz, rcnt = 0, 0
            entries.append((serials, sz, rcnt, parts[3]))
    return entries


def lookup_entry(entries, serial: str, title: str, data_size: int, num_tracks: int):
    # 1. Serial match (highest confidence — PSX, Saturn, MegaCD)
    ns = norm_serial(serial)
    if ns:
        # Also build prefix-stripped variant for MegaCD/Saturn (e.g. "GMMK440700" -> "MK440700" / "MK4407")
        variants = {ns}
        for pfx in ("GM", "GS", "MK", "T"):
            if ns.startswith(pfx) and len(ns) > len(pfx) + 4:
                variants.add(ns[len(pfx):])
        if len(ns) > 6 and ns.endswith("00"):
            variants.add(ns[:-2])

        matches = []
        for serials, sz, rcnt, name in entries:
            for es in serials:
                if es in variants or (len(ns) >= 7 and (es in ns or ns in es)):
                    size_diff = abs(sz - data_size) if (sz > 0 and data_size > 0) else 10**12
                    is_rev = 1 if ("(Rev " in name or "(Alt" in name or "(Beta" in name) else 0
                    matches.append((size_diff, is_rev, len(name), name))
                    break
        if matches:
            matches.sort()
            return matches[0][3]

    # 2. Track 1 data size + track count match (great for PCE-CD, NeoGeo-CD, 3DO, CD-i)
    if data_size > 0:
        size_matches = []
        # Allow ±150 sectors (±352,800 bytes) tolerance for mixed-mode pregap differences
        tol = 150 * 2352
        nt_in = norm_title(title)
        for serials, sz, rcnt, name in entries:
            if sz <= 0:
                continue
            diff = abs(sz - data_size)
            if diff <= tol:
                trk_penalty = 0 if (rcnt == 0 or num_tracks == 0 or abs(rcnt - num_tracks) <= 1) else 1
                title_bonus = 0 if (nt_in and len(nt_in) >= 4 and nt_in in norm_title(name)) else 1
                size_matches.append((title_bonus, trk_penalty, diff, name))
        if size_matches:
            size_matches.sort()
            # Accept exact size match (diff == 0) or unique/title-corroborated near match
            best = size_matches[0]
            if best[2] == 0 or best[0] == 0 or len(size_matches) == 1:
                return best[3]

    # 3. Clean internal title match (fallback if serial & size didn't hit)
    nt = norm_title(title)
    if nt and len(nt) >= 5:
        for serials, sz, rcnt, name in entries:
            if norm_title(name) == nt:
                return name

    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--system", required=True)
    ap.add_argument("--serial", default="")
    ap.add_argument("--title", default="")
    ap.add_argument("--size", type=int, default=0)
    ap.add_argument("--tracks", type=int, default=0)
    ap.add_argument("--offline", action="store_true")
    ap.add_argument("--cache-dir", default="")
    args = ap.parse_args()

    script_dir = os.path.dirname(os.path.abspath(__file__))
    cache_dir = args.cache_dir or os.path.join(script_dir, "cache")
    cache_path = os.path.join(cache_dir, f"{args.system}.tsv")

    source = "Redump Cache"
    entries = load_cache(cache_path)

    if not entries and not args.offline:
        if build_cache(args.system, cache_path):
            entries = load_cache(cache_path)
            source = "Redump Online"

    if not entries:
        sys.exit(1)

    found = lookup_entry(entries, args.serial, args.title, args.size, args.tracks)
    if found:
        print(f"{source}\t{found}")
        sys.exit(0)

    sys.exit(1)


if __name__ == "__main__":
    main()
