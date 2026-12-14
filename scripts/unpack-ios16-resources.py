#!/usr/bin/env python3
"""Unpack iOS 16.7.16 Maui pronunciation rules/userdicts and Eloquence (Kona)
voice presets & dictionaries from extracted OS rootfs files.

Usage: unpack-ios16-resources.py EXTRACT_ROOT OUT_DIR
"""
import glob
import os
import plistlib
import shutil
import sys
import zipfile

MAUI_PWD = b"liEdAgaZeSErf28CavIe"

# konaDialect (0..9) -> (ECILanguageDialect, dialectCode, dylib, languageName)
KONA_DIALECTS = {
    0: (0x00010000, "1.0", "enu", "American English"),
    1: (0x00010001, "1.1", "eng", "British English"),
    2: (0x00020000, "2.0", "esp", "Castilian Spanish"),
    3: (0x00020001, "2.1", "esm", "Mexican Spanish"),
    4: (0x00030000, "3.0", "fra", "French"),
    5: (0x00030001, "3.1", "frc", "Canadian French"),
    6: (0x00040000, "4.0", "deu", "German"),
    7: (0x00050000, "5.0", "ita", "Italian"),
    8: (0x00070001, "7.1", "ptb", "Brazilian Portuguese"),
    9: (0x00090000, "9.0", "fin", "Finnish"),
}

RULE_FILES = (
    ("vocalizer-override-rules.txt", "override.rules"),
    ("vocalizer-user-rules.txt", "user.rules"),
    ("vocalizer-user-rules-compact.txt", "compact.rules"),
)


def main():
    xroot, out = sys.argv[1:3]
    maui_tts = os.path.join(
        xroot,
        "System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework/TTSResources",
    )
    kona_fw = os.path.join(
        xroot,
        "System/Library/PrivateFrameworks/TextToSpeechKonaSupport.framework",
    )

    # 1. Maui per-language pronunciation_rules + built-in userdct_*.dat
    rules_out = os.path.join(out, "TTSResources", "rules")
    os.makedirs(rules_out, exist_ok=True)
    n_langs = 0
    for lang in sorted(os.listdir(maui_tts)):
        lang_dir = os.path.join(maui_tts, lang)
        if not os.path.isdir(lang_dir) or lang in ("common", "Tones"):
            continue
        pr = os.path.join(lang_dir, "pronunciation_rules")
        dst_dir = os.path.join(rules_out, lang)
        wrote = False
        if os.path.isfile(pr):
            with zipfile.ZipFile(pr) as zf:
                names = set(zf.namelist())
                for src_name, dst_name in RULE_FILES:
                    if src_name in names:
                        os.makedirs(dst_dir, exist_ok=True)
                        with open(os.path.join(dst_dir, dst_name), "wb") as f:
                            f.write(zf.read(src_name, pwd=MAUI_PWD))
                        wrote = True
        # Also include any built-in voice binary user dictionary for this language.
        udcts = sorted(glob.glob(os.path.join(lang_dir, "*", "Contents", "userdct_*.dat")))
        if udcts:
            os.makedirs(dst_dir, exist_ok=True)
            shutil.copy2(udcts[0], os.path.join(dst_dir, "userdct.dat"))
            wrote = True
        if wrote:
            n_langs += 1
    print(f"unpack-ios16: unpacked Maui rules for {n_langs} languages")

    # 2. Kona (Eloquence) voice presets and dictionaries
    kona_voices = os.path.join(out, "kona", "voices")
    kona_common = os.path.join(kona_voices, "common")
    os.makedirs(kona_common, exist_ok=True)

    dicts_dir = os.path.join(kona_fw, "Dictionaries")
    if os.path.isdir(dicts_dir):
        for lang in sorted(os.listdir(dicts_dir)):
            ld = os.path.join(dicts_dir, lang)
            if not os.path.isdir(ld):
                continue
            for fn in sorted(os.listdir(ld)):
                if fn.endswith(".kdict"):
                    shutil.copy2(os.path.join(ld, fn), os.path.join(kona_common, f"{lang}_{fn}"))

    presets_path = os.path.join(kona_fw, "KonaVoicePresets.plist")
    with open(presets_path, "rb") as f:
        presets = plistlib.load(f)

    for p in presets:
        d_idx = int(p["konaDialect"])
        if d_idx not in KONA_DIALECTS:
            continue
        eci_dialect, dialect_code, dylib, lang_name = KONA_DIALECTS[d_idx]
        lang = p["languageCode"]
        name = p["name"]
        folder = f"{lang}_{name}"
        vdir = os.path.join(kona_voices, folder)
        os.makedirs(vdir, exist_ok=True)
        hdr = (
            "<kona>\n"
            f"  <langietf>{lang}</langietf>\n"
            f"  <language>{lang_name}</language>\n"
            f"  <voice>{name}</voice>\n"
            f"  <dialect>{eci_dialect}</dialect>\n"
            f"  <dialectcode>{dialect_code}</dialectcode>\n"
            f"  <dylib>{dylib}</dylib>\n"
            f"  <ecivoice>{int(p['eciVoiceNumber'])}</ecivoice>\n"
            f"  <headsize>{int(p['headSize'])}</headsize>\n"
            f"  <pitchbase>{int(p['pitchBase'])}</pitchbase>\n"
            f"  <pitchfluctuation>{int(p['pitchFluctuation'])}</pitchfluctuation>\n"
            f"  <roughness>{int(p['roughness'])}</roughness>\n"
            f"  <breathiness>{int(p['breathiness'])}</breathiness>\n"
            f"  <vocaltract>{int(p['vocalTract'])}</vocaltract>\n"
            f"  <speed>{int(p['speed'])}</speed>\n"
            f"  <volume>{int(p['volume'])}</volume>\n"
            "  <frequencyhz>11025</frequencyhz>\n"
            "</kona>\n"
        )
        with open(os.path.join(vdir, "broker.hdr"), "w", encoding="utf-8", newline="\n") as f:
            f.write(hdr)
    print(f"unpack-ios16: staged {len(presets)} Eloquence voice presets")

    # 3. MacinTalk: SpeechDictionary resources + all 19 built-in MacinTalk 3 voices
    sdict_fw = os.path.join(
        xroot,
        "System/Library/PrivateFrameworks/SpeechDictionary.framework",
    )
    mt_voices = os.path.join(out, "macintalk", "voices")
    mt_common = os.path.join(mt_voices, "common")
    os.makedirs(mt_common, exist_ok=True)
    if os.path.isdir(sdict_fw):
        for fn in sorted(os.listdir(sdict_fw)):
            src = os.path.join(sdict_fw, fn)
            if os.path.isfile(src):
                shutil.copy2(src, os.path.join(mt_common, fn))

    # Classic vs iOS 16 friendly display names for renamed/spaced MacinTalk 3 voices.
    MT_DISPLAY = {
        "BadNews":    "Bad News",
        "GoodNews":   "Good News",
        "Deranged":   "Wobble (Deranged)",
        "Hysterical": "Jester (Hysterical)",
        "Princess":   "Superstar (Princess)",
    }
    en_us_dir = os.path.join(maui_tts, "en-US")
    n_mt = 0
    if os.path.isdir(en_us_dir):
        for entry in sorted(os.listdir(en_us_dir)):
            vb_res = os.path.join(
                en_us_dir, entry, "Contents", "VoiceBundle", "Contents", "Resources"
            )
            vd = os.path.join(vb_res, "VoiceDescription")
            if not os.path.isfile(vd):
                continue
            display = MT_DISPLAY.get(entry, entry)
            gender = "neutral"
            outer_plist = os.path.join(en_us_dir, entry, "Info.plist")
            if os.path.isfile(outer_plist):
                try:
                    with open(outer_plist, "rb") as f:
                        opl = plistlib.load(f)
                    mp = opl.get("MobileAssetProperties", {})
                    if mp.get("Gender"):
                        gender = str(mp["Gender"]).lower()
                except Exception:
                    pass
            vdir = os.path.join(mt_voices, f"en-US_{entry}")
            res_dst = os.path.join(vdir, "Resources")
            os.makedirs(res_dst, exist_ok=True)
            for fn in sorted(os.listdir(vb_res)):
                src = os.path.join(vb_res, fn)
                if os.path.isfile(src):
                    shutil.copy2(src, os.path.join(res_dst, fn))
            hdr = (
                "<macintalk>\n"
                "  <langietf>en-US</langietf>\n"
                "  <language>American English</language>\n"
                f"  <voice>{display}</voice>\n"
                f"  <gender>{gender}</gender>\n"
                "  <frequencyhz>22050</frequencyhz>\n"
                "</macintalk>\n"
            )
            with open(os.path.join(vdir, "broker.hdr"), "w", encoding="utf-8", newline="\n") as f:
                f.write(hdr)
            n_mt += 1
    print(f"unpack-ios16: staged {n_mt} MacinTalk voices")


if __name__ == "__main__":
    main()
