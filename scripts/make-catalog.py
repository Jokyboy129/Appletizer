"""Write the downloadable voices from Apple's MobileAsset catalogs as the JSON
the app reads, each tagged with the engine its data runs on.
Usage: make-catalog.py VOCALIZER.xml COMBINED.xml CUSTOMVOICE.xml [TTSAX.xml] OUT.json

  vauto  VoiceServicesVocalizerVoice FormatVersion 4: iOS 6's premium voices
  ve131  FormatVersion 5: iOS 7.1's premium voices
         CustomVoice compatibility 3: iOS 8.2's Siri voices
  ve151  FormatVersion 7, compatibility 6: what iOS 9.3 to 15 download
         CombinedVocalizerVoices: the further voices iOS 10 to 15 offer
         CustomVoice compatibility 5: iOS 10's Siri voices
  ve2    TTSAXResourceModelAssets Type=Maui: iOS 16+ compact, enhanced and premium voices

Names come from each pack's own broker header, read with HTTP range requests:
the catalogs name only the newer entries, and some voices were renamed or
replaced between iOS versions."""
import json
import plistlib
import re
import struct
import sys
import time
import urllib.request
import zlib


def get(url, start, end):
    req = urllib.request.Request(url, headers={"Range": f"bytes={start}-{end}"})
    for attempt in range(5):
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                return r.read()
        except OSError:
            if attempt == 4:
                raise
            time.sleep(2 ** attempt)


def headers(url, size):
    """Every broker header inside a remote zip, as {voice folder: text}. The
    folder is the member's path below AssetData/<pack>/, which is how the app
    installs it: "" for a one-voice pack, "compact" or "premium" for the
    two-voice packs."""
    tail = get(url, max(0, size - 65558), size - 1)
    eocd = tail.rfind(b"PK\x05\x06")
    cd_size, cd_off = struct.unpack_from("<II", tail, eocd + 12)
    cd = get(url, cd_off, cd_off + cd_size - 1)
    found = {}
    p = 0
    while cd[p:p + 4] == b"PK\x01\x02":
        method, = struct.unpack_from("<H", cd, p + 10)
        csize, = struct.unpack_from("<I", cd, p + 20)
        nl, el, cl = struct.unpack_from("<HHH", cd, p + 28)
        loff, = struct.unpack_from("<I", cd, p + 42)
        name = cd[p + 46:p + 46 + nl].decode()
        parts = name.split("/")
        if parts[0] == "AssetData" and parts[-1] in ("broker.hdr.asset", "broker.hdr"):
            lnl, lel = struct.unpack_from("<HH", get(url, loff, loff + 29), 26)
            start = loff + 30 + lnl + lel
            data = get(url, start, start + csize - 1)
            text = (zlib.decompress(data, -15) if method == 8 else data).decode("utf-8", "replace")
            found["/".join(parts[2:-1])] = text
        p += 46 + nl + el + cl
    if not found:
        raise SystemExit(f"make-catalog: no broker header in {url}")
    return found


def tag(xml, name):
    m = re.search(rf"<{name}>([^<]*)</{name}>", xml)
    return m.group(1) if m else ""


def entry(engine, a, lang):
    url = a["__BaseURL"] + a["__RelativePath"]
    voices = []
    for folder, hdr in sorted(headers(url, a["_DownloadSize"]).items()):
        model = tag(hdr, "voicemodel")
        voices.append({
            "folder": folder,
            "name": tag(hdr, "voice"),
            "model": model,
            "footprint": "compact" if model.startswith("bet") else "premium",
        })
    return {
        "engine": engine,
        "language": lang,
        "name": voices[-1]["name"],
        "voices": voices,
        "url": url,
        "bytes": a["_DownloadSize"],
        "unpacked": a["_UnarchivedSize"],
        "sha1": a["_Measurement"].hex(),
    }


def maui_packs(assets):
    """Build ve2 pack entries from TTSAXResourceModelAssets.xml.
    Prefers _CompatibilityVersion == 1 (matching iOS 16's Maui engine) when a
    voice appears in both compatibility versions."""
    best = {}
    for a in assets:
        if a.get("Type") != "Maui":
            continue
        langs = a.get("Languages") or []
        name = a.get("Name")
        fp = a.get("Footprint")
        if not langs or not name or fp not in ("compact", "enhanced", "premium"):
            continue
        key = (langs[0], name, fp)
        compat = a.get("_CompatibilityVersion", 0)
        rank = (1 if compat == 1 else 0, compat, a.get("_ContentVersion", 0))
        if key not in best or rank > best[key][0]:
            best[key] = (rank, a)
    out = []
    for (lang, name, fp), (_, a) in sorted(best.items()):
        out.append({
            "engine": "ve2",
            "language": lang,
            "name": name,
            "voices": [{
                "folder": "",
                "name": name,
                "model": a.get("VOPVersion") or fp,
                "footprint": fp,
            }],
            "url": a["__BaseURL"] + a["__RelativePath"],
            "bytes": a["_DownloadSize"],
            "unpacked": a["_UnarchivedSize"],
            "sha1": a["_Measurement"].hex(),
        })
    return out


FOOTPRINT_ORDER = {"premium": 0, "enhanced": 1, "compact": 2}

MAC_SUCATALOGS = (
    "https://swscan.apple.com/content/catalogs/others/"
    "index-10.9-mountainlion-lion-snowleopard-leopard.merged-1.sucatalog",
    "https://swscan.apple.com/content/catalogs/others/"
    "index-10.11-10.10-10.9-mountainlion-lion-snowleopard-leopard.merged-1.sucatalog",
)
MAC_DISPLAY = {"sinji": "Sin-Ji", "meijia": "Mei-Jia", "tingting": "Ting-Ting", "yaling": "Ya-Ling"}
MAC_ERAS = {"10.7": "mac107", "10.8": "mac108", "10.9": "mac109", "10.11": "mac1011"}


def mac_has_compact(url, name):
    import bz2, struct, xml.etree.ElementTree as ET

    req = urllib.request.Request(url, headers={"Range": "bytes=0-65535"})
    with urllib.request.urlopen(req, timeout=30) as r:
        buf = r.read()
    _, hlen, _, toc_c, _, _ = struct.unpack(">4sHHQQI", buf[:28])
    heap = hlen + toc_c
    toc = zlib.decompress(buf[hlen:heap]).decode("utf-8")
    root = ET.fromstring(toc)
    for f in root.iter("file"):
        if f.findtext("name") != "Bom":
            continue
        d = f.find("data")
        off = heap + int(d.findtext("offset"))
        length = int(d.findtext("length"))
        if off + length > len(buf):
            req = urllib.request.Request(url, headers={"Range": f"bytes=0-{off + length - 1}"})
            with urllib.request.urlopen(req, timeout=30) as r:
                buf = r.read()
        bom = bz2.decompress(buf[off:off + length])
        return f"{name}Compact.SpeechVoice".encode("utf-8") in bom
    return False


def mac_packs():
    import concurrent.futures

    prods = {}
    for cat_url in MAC_SUCATALOGS:
        with urllib.request.urlopen(cat_url, timeout=120) as r:
            prods.update(plistlib.loads(r.read()).get("Products", {}))

    def describe(item):
        _, prod = item
        pkgs = prod.get("Packages", [])
        if len(pkgs) != 1:
            return None
        pkg = pkgs[0]
        fname = pkg["URL"].rsplit("/", 1)[1]
        if not (fname.startswith("MLV_") or fname.startswith("MultiLingualVoice_")):
            return None
        dist_url = prod["Distributions"]["English"].replace("http://", "https://")
        with urllib.request.urlopen(dist_url, timeout=120) as r:
            dist = r.read().decode("utf-8", "replace")
        m_tag = re.search(r"<tag>(VOICEID:[^<]*;VERSION:[^<]*)</tag>", dist)
        mins = re.findall(r"compareVersions\(plistKeyValue, '([\d.]+)'\) &lt; 0", dist)
        if m_tag and mins:
            f = dict(kv.split(":", 1) for kv in m_tag.group(1).split(";") if ":" in kv)
        else:
            m = re.match(r"MultiLingualVoice_([a-z]+)_([A-Za-z]+)_([a-z]+)\.pkg", fname)
            vid = re.search(r"<tag>VOICEID:([^<]*premium[^<]*)</tag>", dist)
            ver = re.search(r"compareVersions\(bundleKeyValue, '([\d.]+)'\)", dist)
            mins = re.findall(r"ProductVersion, '([\d.]+)'\) &lt; 0", dist)[:1]
            if not (m and vid and ver and mins):
                return None
            f = {
                "NAME": MAC_DISPLAY.get(m.group(3), m.group(3).capitalize()),
                "LOCALE": f"{m.group(1)}_{m.group(2)}",
            }
        era = MAC_ERAS.get(mins[0])
        if not era:
            return None
        name = f["NAME"]
        lang = f["LOCALE"].replace("_", "-")
        size = pkg["Size"]
        url = pkg["URL"].replace("http://", "https://")
        if mac_has_compact(url, name):
            voices = [
                {"folder": name, "name": name, "model": "premium", "footprint": "premium"},
                {"folder": f"{name}Compact", "name": name, "model": "compact", "footprint": "compact"},
            ]
        else:
            voices = [{"folder": "", "name": name, "model": "premium", "footprint": "premium"}]
        return (
            prod.get("PostDate"),
            {
                "engine": era,
                "language": lang,
                "name": name,
                "voices": voices,
                "url": url,
                "bytes": size,
                "unpacked": size,
                "sha1": "",
            },
        )

    with concurrent.futures.ThreadPoolExecutor(16) as ex:
        latest = {}
        for item in ex.map(describe, prods.items()):
            if not item:
                continue
            date, pack = item
            key = (pack["engine"], pack["language"], pack["name"])
            if key not in latest or (date and (not latest[key][0] or date > latest[key][0])):
                latest[key] = (date, pack)
        return [pack for _, pack in latest.values()]


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--merge-mac":
        out_path = sys.argv[2]
        packs = [p for p in json.load(open(out_path))["packs"] if p.get("engine") not in MAC_ERAS.values()]
        mac = mac_packs()
        packs.extend(mac)
        packs.sort(key=lambda p: (p["language"], p["engine"], p["name"],
                                  FOOTPRINT_ORDER.get(p["voices"][0]["footprint"], 9)))
        json.dump({"packs": packs}, open(out_path, "w"), indent=1, ensure_ascii=False)
        print(f"make-catalog: merged {len(mac)} macOS packs ({len(packs)} total)")
        sys.exit(0)
    vocalizer = plistlib.load(open(sys.argv[1], "rb"))["Assets"]
    combined = plistlib.load(open(sys.argv[2], "rb"))["Assets"]
    custom = plistlib.load(open(sys.argv[3], "rb"))["Assets"]
    ttsax = plistlib.load(open(sys.argv[4], "rb"))["Assets"] if len(sys.argv) > 5 else []
    out_path = sys.argv[5] if len(sys.argv) > 5 else sys.argv[4]
    packs = []
    for a in vocalizer:
        if a.get("FormatVersion") == "4":
            packs.append(entry("vauto", a, a["Language"]))
        elif a.get("FormatVersion") == "5":
            packs.append(entry("ve131", a, a["Language"]))
        elif a.get("FormatVersion") == "7" and str(a.get("_CompatibilityVersion")) == "6":
            packs.append(entry("ve151", a, a["Languages"][0]))
    for a in combined:
        packs.append(entry("ve151", a, a["Languages"][0]))
    for a in custom:
        engine = {"3": "ve131", "5": "ve151"}.get(str(a.get("_CompatibilityVersion")))
        if engine:
            packs.append(entry(engine, a, a["Languages"][0]))
    packs.extend(maui_packs(ttsax))
    packs.sort(key=lambda p: (p["language"], p["engine"], p["name"],
                              FOOTPRINT_ORDER.get(p["voices"][0]["footprint"], 9)))
    json.dump({"packs": packs}, open(out_path, "w"), indent=1, ensure_ascii=False)
    print(f"make-catalog: {len(packs)} packs")
