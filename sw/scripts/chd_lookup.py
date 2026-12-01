#!/usr/bin/env python3
"""
chd_lookup.py — Online Redump title lookup & compact local cache for MiSTer SuperDock ripper.

Downloads Libretro Redump .dat metadata once per console system via curl/urllib,
compiles a compact TSV index under <script_dir>/cache/<system>.tsv, and resolves
disc serial / track size / internal title to the official Redump game name.
"""

import argparse
import base64
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request

MAX_RESPONSE_BYTES = 32 * 1024 * 1024  # 32 MiB cap to protect 1 GiB MiSTer RAM

USER_AGENT = "mister-chd-accel/1.8 (https://github.com/mister-chd-accel)"
CA_BUNDLE_CANDIDATES = (
    "/media/fat/Scripts/.config/downloader/cacert.pem",  # Up-to-date Mozilla CA bundle on MiSTer
    "/etc/ssl/certs/ca-certificates.crt",                # Debian / Ubuntu / Mint
)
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


def find_ca_bundle() -> str:
    for path in CA_BUNDLE_CANDIDATES:
        if os.path.isfile(path) and os.path.getsize(path) > 0:
            return path
    return ""


def fetch_text(url: str, timeout: int = 25) -> str:
    # Enforce HTTPS-only fetches with strict TLS certificate verification.
    if not url.startswith("https://"):
        return ""

    # Prefer curl on MiSTer Linux with an up-to-date CA bundle (MiSTer's /etc/ssl/certs/cacert.pem
    # predates Let's Encrypt ISRG Root X1 used by MusicBrainz, whereas MiSTer downloader ships a
    # fresh Mozilla cacert.pem). Only fall back to urllib if curl binary is missing.
    ca_bundle = find_ca_bundle()
    base_cmd = [
        "curl", "-fsSL",
        "-A", USER_AGENT,
        "--connect-timeout", "5",
        "--max-time", str(timeout),
        "--max-filesize", str(MAX_RESPONSE_BYTES),
    ]
    if ca_bundle:
        base_cmd += ["--cacert", ca_bundle]

    try:
        res = subprocess.run(
            base_cmd + ["--", url],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        if res.returncode == 0 and len(res.stdout) <= MAX_RESPONSE_BYTES:
            return res.stdout.decode("utf-8", errors="replace")
        return ""
    except FileNotFoundError:
        pass
    except Exception:
        return ""
    try:
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        with urllib.request.urlopen(req, timeout=timeout) as r:
            raw = r.read(MAX_RESPONSE_BYTES + 1)
            if len(raw) > MAX_RESPONSE_BYTES:
                return ""
            return raw.decode("utf-8", errors="replace")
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

    cache_dir = os.path.dirname(cache_path)
    os.makedirs(cache_dir, exist_ok=True)
    tmp_path = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=cache_dir,
            prefix=f".{system}.", suffix=".tmp", delete=False
        ) as f:
            tmp_path = f.name
            for serials, sz, rcnt, name in all_entries:
                s_field = ",".join(serials)
                clean_name = name.replace("\t", " ").replace("\r", "").replace("\n", "")
                f.write(f"{s_field}\t{sz}\t{rcnt}\t{clean_name}\n")
        os.replace(tmp_path, cache_path)
        tmp_path = None
    finally:
        if tmp_path and os.path.exists(tmp_path):
            try:
                os.unlink(tmp_path)
            except OSError:
                pass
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


def compute_mb_discid(leadout: int, offsets: list) -> str:
    """Compute official MusicBrainz DiscID from TOC offsets (all already +150)."""
    parts = [f"{1:02X}{len(offsets):02X}{leadout:08X}"]
    for i in range(99):
        off = offsets[i] if i < len(offsets) else 0
        parts.append(f"{off:08X}")
    digest = hashlib.sha1("".join(parts).encode("ascii")).digest()
    b64 = base64.b64encode(digest).decode("ascii")
    return b64.replace("+", ".").replace("/", "_").replace("=", "-")


def compute_cddb_discid(leadout: int, offsets: list) -> str:
    """Compute 8-hex-digit FreeDB / GnuDB DiscID from TOC offsets (all +150)."""
    def digit_sum(n: int) -> int:
        s = 0
        while n > 0:
            s += n % 10
            n //= 10
        return s

    n = sum(digit_sum(off // 75) for off in offsets)
    t = (leadout // 75) - (offsets[0] // 75)
    discid = ((n % 0xFF) << 24) | (t << 8) | len(offsets)
    return f"{discid:08x}"


def load_audio_cache(cache_path: str) -> dict:
    cache = {}
    if not os.path.isfile(cache_path):
        return cache
    with open(cache_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) >= 4:
                mb_id, cddb_id, src, title = parts[0], parts[1], parts[2], parts[3]
                if mb_id:
                    cache[("mb", mb_id)] = (src, title)
                if cddb_id:
                    cache[("cddb", cddb_id)] = (src, title)
    return cache


def append_audio_cache(cache_path: str, mb_id: str, cddb_id: str, src: str, title: str):
    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    clean_title = title.replace("\t", " ").replace("\r", "").replace("\n", "").strip()
    with open(cache_path, "a", encoding="utf-8") as f:
        f.write(f"{mb_id}\t{cddb_id}\t{src}\t{clean_title}\n")


def query_musicbrainz(mb_id: str, leadout: int = 0, offsets: list = None):
    """Query MusicBrainz DiscID WS/2 API (with optional fuzzy TOC fallback) -> 'Artist - Album'."""
    if not mb_id:
        return None
    qs = "inc=artists&fmt=json"
    if leadout > 0 and offsets:
        toc_param = "+".join(["1", str(len(offsets)), str(leadout)] + [str(o) for o in offsets])
        qs = f"toc={toc_param}&{qs}"
    url = f"https://musicbrainz.org/ws/2/discid/{urllib.parse.quote(mb_id)}?{qs}"
    text = fetch_text(url, timeout=8)
    if not text:
        return None
    try:
        data = json.loads(text)
    except Exception:
        return None

    releases = data.get("releases") or []
    if not releases:
        return None

    def release_rank(rel):
        status = (rel.get("status") or "").lower()
        country = (rel.get("country") or "").upper()
        st_score = 0 if status == "official" else 1
        c_score = 0 if country in ("US", "XW", "GB", "CA") else 1
        return (st_score, c_score, len(rel.get("title") or ""))

    releases.sort(key=release_rank)
    best = releases[0]
    album = (best.get("title") or "").strip()

    credits = best.get("artist-credit") or []
    artist_parts = []
    for ac in credits:
        if isinstance(ac, dict):
            name = (ac.get("name") or (ac.get("artist") or {}).get("name") or "").strip()
            jp = ac.get("joinphrase") or ""
            if name:
                artist_parts.append(name + jp)
    artist = "".join(artist_parts).strip()

    if artist and album:
        return f"{artist} - {album}"
    return album or artist or None


def query_gnudb(cddb_id: str, leadout: int, offsets: list):
    """Fallback TOC query against GnuDB (FreeDB) returning 'Artist - Album' or None."""
    if not cddb_id or not offsets:
        return None
    total_sec = leadout // 75
    off_str = "+".join(str(o) for o in offsets)
    url = (
        f"https://gnudb.gnudb.org/~cddb/cddb.cgi?"
        f"cmd=cddb+query+{urllib.parse.quote(cddb_id)}+{len(offsets)}+{off_str}+{total_sec}"
        f"&hello=mister+localhost+mister-chd-accel+1.8&proto=6"
    )
    text = fetch_text(url, timeout=4)
    if not text:
        return None

    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines:
        return None

    raw_title = None
    first = lines[0]
    if first.startswith("200 "):
        # Format: 200 <category> <discid> <Artist / Album>
        parts = first.split(" ", 3)
        if len(parts) >= 4:
            raw_title = parts[3].strip()
    elif first.startswith(("210 ", "211 ")):
        # Multi-match: second line is "<category> <discid> <Artist / Album>"
        for ln in lines[1:]:
            if ln == ".":
                break
            parts = ln.split(" ", 2)
            if len(parts) >= 3:
                raw_title = parts[2].strip()
                break

    if not raw_title:
        return None
    # Convert standard FreeDB "Artist / Album" -> "Artist - Album"
    if " / " in raw_title:
        artist, album = raw_title.split(" / ", 1)
        return f"{artist.strip()} - {album.strip()}"
    return raw_title


def lookup_audiocd(mb_id: str, toc_str: str, cache_path: str, offline: bool):
    offsets = []
    leadout = 0
    if toc_str:
        nums = [int(x) for x in toc_str.split() if x.isdigit()]
        if len(nums) >= 2:
            leadout = nums[0]
            offsets = nums[1:]

    if not mb_id and offsets and leadout > 0:
        mb_id = compute_mb_discid(leadout, offsets)
    cddb_id = compute_cddb_discid(leadout, offsets) if (offsets and leadout > 0) else ""

    cache = load_audio_cache(cache_path)
    if mb_id and ("mb", mb_id) in cache:
        _, title = cache[("mb", mb_id)]
        return ("AudioCD Cache", title)
    if cddb_id and ("cddb", cddb_id) in cache:
        _, title = cache[("cddb", cddb_id)]
        return ("AudioCD Cache", title)

    if offline:
        return None

    title = query_musicbrainz(mb_id, leadout, offsets)
    if title:
        append_audio_cache(cache_path, mb_id, cddb_id, "MusicBrainz", title)
        return ("MusicBrainz", title)

    title = query_gnudb(cddb_id, leadout, offsets)
    if title:
        append_audio_cache(cache_path, mb_id, cddb_id, "GnuDB", title)
        return ("GnuDB", title)

    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--system", required=True)
    ap.add_argument("--serial", default="")
    ap.add_argument("--title", default="")
    ap.add_argument("--size", type=int, default=0)
    ap.add_argument("--tracks", type=int, default=0)
    ap.add_argument("--toc", default="")
    ap.add_argument("--offline", action="store_true")
    ap.add_argument("--cache-dir", default="")
    args = ap.parse_args()

    valid_systems = set(SYSTEM_DATS.keys()) | {"AudioCD"}
    if args.system not in valid_systems:
        sys.exit(2)

    script_dir = os.path.dirname(os.path.abspath(__file__))
    cache_dir = args.cache_dir or os.path.join(script_dir, "cache")
    cache_path = os.path.join(cache_dir, f"{args.system}.tsv")

    def clean_tsv_field(s: str) -> str:
        return s.replace("\t", " ").replace("\r", "").replace("\n", "").strip()

    # Audio CD path: strictly only runs when --system AudioCD
    if args.system == "AudioCD":
        res = lookup_audiocd(args.serial, args.toc, cache_path, args.offline)
        if res:
            print(f"{clean_tsv_field(res[0])}\t{clean_tsv_field(res[1])}")
            sys.exit(0)
        sys.exit(1)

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
        print(f"{clean_tsv_field(source)}\t{clean_tsv_field(found)}")
        sys.exit(0)

    sys.exit(1)


if __name__ == "__main__":
    main()
