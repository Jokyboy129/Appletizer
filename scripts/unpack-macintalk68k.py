#!/usr/bin/env python3
"""Extract MacinTalk 1 (1984), MacinTalk 2 (1992), and MacinTalk Pro Spanish
(cami, 1996) from outSPOKEN.bin + unpacked PlainTalk 1.5 Tomes into Appletizer's
built-in voice directory layout:

  <out>/macintalk1/common/macintalk1/...
  <out>/macintalk1/en-US_Male/broker.hdr
  <out>/macintalk1/en-US_Female/broker.hdr

  <out>/macintalk2/common/macintalk2/...
  <out>/macintalk2/common/voices/<Name>/...
  <out>/macintalk2/en-US_<SafeName>/broker.hdr  (10 voices)

  <out>/macintalkpro_es/common/macintalkespanol/...
  <out>/macintalkpro_es/common/voices/Carlos/...
  <out>/macintalkpro_es/common/voices/Catalina/...
  <out>/macintalkpro_es/es-MX_Carlos/broker.hdr
  <out>/macintalkpro_es/es-MX_Catalina/broker.hdr
"""
import glob
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "mt68k"))

import ospextract  # noqa: E402
import rsrc  # noqa: E402
import smi  # noqa: E402


def safe_folder(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9]+", "_", name).strip("_")


def write_broker(voice_dir: str, name: str, lang_ietf: str, language: str, osp_id: str) -> None:
    os.makedirs(voice_dir, exist_ok=True)
    xml = (
        "<macintalk68k>\n"
        f"  <voice>{name}</voice>\n"
        f"  <langietf>{lang_ietf}</langietf>\n"
        f"  <language>{language}</language>\n"
        f"  <ospid>{osp_id}</ospid>\n"
        "</macintalk68k>\n"
    )
    with open(os.path.join(voice_dir, "broker.hdr"), "w", encoding="utf-8") as f:
        f.write(xml)


def carve_tomes(tome_paths, wanted_creator: str):
    """Decode every resource fork for `wanted_creator` from raw Apple Installer Tomes."""
    pieces = {}
    order = []
    for disk_idx, path in enumerate(sorted(tome_paths)):
        with open(path, "rb") as f:
            tome = f.read()
        for sec in smi.tome_sections(tome):
            if sec["creator"] != wanted_creator:
                continue
            name = sec["name"]
            if name not in pieces:
                pieces[name] = []
                order.append(name)
            pieces[name].append((disk_idx, tome, sec))

    results = []
    for name in order:
        plist = pieces[name]
        ftype = plist[0][2]["type"]
        if len(plist) == 1:
            _disk, tome, sec = plist[0]
            fork = smi._decode(tome, sec["roff"], sec["rsize"], None)
        else:
            decoded = [smi._decode(tome, sec["roff"], sec["rsize"], None) for _d, tome, sec in plist]
            heads = [d for d in decoded if smi._is_head(d) is not None]
            tails = [d for d in decoded if smi._is_head(d) is None]
            if len(heads) != 1:
                raise RuntimeError(f"{name}: expected 1 head piece, got {len(heads)}")
            total_size = smi._is_head(heads[0])
            fork = heads[0] + b"".join(tails)
            if len(fork) != total_size:
                raise RuntimeError(f"{name}: assembled {len(fork)} bytes, header declares {total_size}")
        # Validate resource fork
        rsrc.parse(fork)
        results.append((name, ftype, wanted_creator, fork))
    return results


def main() -> int:
    if len(sys.argv) != 4:
        print(f"usage: {sys.argv[0]} <outSPOKEN.bin> <plaintalk15_dir> <out_dir>", file=sys.stderr)
        return 2
    outspoken_bin, pt15_dir, out_dir = sys.argv[1:4]
    if os.path.exists(out_dir):
        shutil.rmtree(out_dir)

    # 1. MacinTalk 1 (1984) from outSPOKEN.bin
    mt1_root = os.path.join(out_dir, "macintalk1")
    mt1_common = os.path.join(mt1_root, "common")
    ospextract.extract(outspoken_bin, mt1_common)
    if not os.path.isfile(os.path.join(mt1_common, "macintalk1", "DRVR_1030.bin")):
        raise RuntimeError("failed to extract MacinTalk 1 DRVR_1030.bin")
    write_broker(os.path.join(mt1_root, "en-US_Male"), "Male", "en-US", "American English", "male")
    write_broker(os.path.join(mt1_root, "en-US_Female"), "Female", "en-US", "American English", "female")
    print("unpack-macintalk68k: macintalk1: 2 voices (Male, Female)")

    # Locate English TTS Tomes and Mexican Spanish TTS Tomes under pt15_dir
    eng_tomes = [
        p for p in glob.glob(os.path.join(pt15_dir, "**", "English TTS Tome *"), recursive=True)
        if not p.endswith(".rsrc") and os.path.isfile(p)
    ]
    mex_tomes = [
        p for p in glob.glob(os.path.join(pt15_dir, "**", "Mexican Spanish TTS Tome *"), recursive=True)
        if not p.endswith(".rsrc") and os.path.isfile(p)
    ]
    if len(eng_tomes) < 3:
        raise RuntimeError(f"expected English TTS Tomes in {pt15_dir}, found {len(eng_tomes)}")
    if len(mex_tomes) < 3:
        raise RuntimeError(f"expected Mexican Spanish TTS Tomes in {pt15_dir}, found {len(mex_tomes)}")

    # 2. MacinTalk 2 (1992) + 10 voices from English TTS Tomes
    mt2_root = os.path.join(out_dir, "macintalk2")
    mt2_common = os.path.join(mt2_root, "common")
    mt2_voices = []
    for name, ftype, _creator, fork in carve_tomes(eng_tomes, "mtk2"):
        if ftype == "thng":
            ospextract.take(fork, ospextract.WANTED["macintalk2"],
                            os.path.join(mt2_common, "macintalk2"), "MacinTalk 2")
        elif ftype == "ttvf":
            ospextract.take(fork, ospextract.WANTED["voice"],
                            os.path.join(mt2_common, "voices", ospextract._safe(name)), name)
            write_broker(
                os.path.join(mt2_root, f"en-US_{safe_folder(name)}"),
                name, "en-US", "American English", f"mtk2:{name}",
            )
            mt2_voices.append(name)
    if len(mt2_voices) != 10:
        raise RuntimeError(f"expected 10 MacinTalk 2 voices, got {len(mt2_voices)}: {mt2_voices}")
    print(f"unpack-macintalk68k: macintalk2: {len(mt2_voices)} voices ({', '.join(sorted(mt2_voices))})")

    # 3. MacinTalk Pro Spanish (cami, 1996) + Carlos & Catalina from Mexican Spanish TTS Tomes
    es_root = os.path.join(out_dir, "macintalkpro_es")
    es_common = os.path.join(es_root, "common")
    es_voices = []
    for name, ftype, _creator, fork in carve_tomes(mex_tomes, "cami"):
        if ftype == "thng":
            ospextract._write_fork(fork, os.path.join(es_common, "macintalkespanol"))
        elif ftype == "ttvf":
            ospextract._write_fork(fork, os.path.join(es_common, "voices", ospextract._safe(name)))
            write_broker(
                os.path.join(es_root, f"es-MX_{safe_folder(name)}"),
                name, "es-MX", "Mexican Spanish", f"cami:{name}",
            )
            es_voices.append(name)
    if sorted(es_voices) != ["Carlos", "Catalina"]:
        raise RuntimeError(f"expected Carlos & Catalina, got {es_voices}")
    print(f"unpack-macintalk68k: macintalkpro_es: {len(es_voices)} voices ({', '.join(sorted(es_voices))})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
