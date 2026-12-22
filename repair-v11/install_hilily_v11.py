#!/usr/bin/env python3
"""Atomic, verified upgrade of an existing HiLily Zhengchen V1.0 project."""
from pathlib import Path
from datetime import datetime
import argparse
import hashlib
import os
import shutil
import sys
import urllib.request

BASE = "https://raw.githubusercontent.com/thanhnha01/xiaozhi-esp32/hilily-zhengchen-v1.1-repair/repair-v11/payload/"
MANIFEST = {'main/application.cc': {'base': '793cfa8563c88d20ea1864630c1f9970526b55115d631848ff28681101a716d3', 'sha256': 'a013622e2bd12e05e12b18849cb4aa859c6c244479a43062827b6e74d78d661e', 'normalized': '20ad4d914cef398b6299cd01a0bad3e71bafa39058ca7891096286f3fe4e4598'}, 'main/assets.cc': {'base': 'afce54c0d0daad4459980b7aa9f4d62e26be9e742b88b0fb7528dfb8c6061345', 'sha256': '2893729093e21525d0188108fff07830cae090f8f46069374e86197731a15b5c', 'normalized': '47a3323771058b888a2bd19fb9ede99049011580f44feb2f377f59bf9813868b'}, 'main/audio/audio_service.cc': {'base': 'af28cfc59cadd1dd7277f52d1f63af46a2b9b7f291f899794d740d206dd7be3a', 'sha256': 'e78f0d6932472ce79bdc3f7331d4d001a20e8fd591a31a8e38bfeceee255f284', 'normalized': '5eabf5b67fe248734372b900b034daf39a3f1ffac57f7bee9ad3082740087bcc', 'previous': 'd815885066c147b9b1df9dfb3bdef2feb51eeb4c2c5ab025b85a982306a7d27c'}, 'main/audio/audio_service.h': {'base': '8cc4e6c9a0bcce6593f8398a4b923840b409e5720769058965f70a76a402389b', 'sha256': '02892df8e296cba7de1f04c485e739ed88506af49d9b07d60e095550254a129a', 'normalized': '179b81dd15a6d590457a6772a777c208623cfadce1230fa146aac7249d965d2e'}, 'main/audio/engines/afe_audio_engine.cc': {'base': 'e949b785dbf7b82633c70712dccaa39e3e03bbc2da79e00320e05474cb8efc27', 'sha256': '03a213eab35c9be1762a17b638dd7d5f1dfa2acf9c475dc62556414a62209efe', 'normalized': 'd6a8e190914ce3720165b4ca462c8cba8810cae2a3cfca89afc2b136ffba84c8'}, 'main/audio/player/stream_media_player.cc': {'base': 'b62eaae6920ccf97c0fcbb844c5adc25709a2f6a093188a5bc0d91089aaacd4b', 'sha256': '85e596c4822e5c917cdc643d84e751e1b42263c8c51de951c6f03bbf4a71b716', 'normalized': '85e596c4822e5c917cdc643d84e751e1b42263c8c51de951c6f03bbf4a71b716'}, 'main/audio/player/stream_media_player.h': {'base': '9d37cbfd354168e0afa1158432049b30eba6831fa4abe5ff6290a98591538dc7', 'sha256': 'ae6b79dd469c2270bbbd360971aee638940164a0a27baee9e1167b37b073eb19', 'normalized': 'ae6b79dd469c2270bbbd360971aee638940164a0a27baee9e1167b37b073eb19'}, 'main/mcp_server.cc': {'base': 'd22ca748e01720073c2cd1e2cb19298deaa11dbdb4c4de34b51795b52e13ded7', 'sha256': 'fa2dcd9889fcd1b885476f21b3dab025bb6b51353bb37e130f62207d1acae819', 'normalized': 'e3eeb2c6c087eeff75cf80f6c21cb1e796e68413bff175a1f92bb0b2ce70db87'}, 'scripts/build_default_assets.py': {'base': '71a31750445a0c3417a31161bbc8817a5f7545a304e6eb7e5c128fb193ca5a03', 'sha256': '25e6a8706f9934052009bd116d4c6e6194d1dd83d849d01aca0b7596f53cebe9', 'normalized': '0148ae8160dd4530f668e68d3a9ac2ef10e3f181f3685c538b8959e38d771915'}, 'main/audio/tts_jitter_buffer.h': {'base': None, 'sha256': 'ff77904e2f9d113e6b3a25239a8eafc1ddca7295a32c68e7be5dadee5128cc47', 'normalized': 'ff77904e2f9d113e6b3a25239a8eafc1ddca7295a32c68e7be5dadee5128cc47', 'previous': '7f0debd2e686180399c1f1dd4173d0b04f9d7f6cae818765864a2adcc1b73db3'}, 'scripts/tests/test_hilily_v11.py': {'base': None, 'sha256': '3aa700011a4bda6e948e5294f622ab2c4155055a34dbb394379c35b91b8a2b33', 'normalized': '3aa700011a4bda6e948e5294f622ab2c4155055a34dbb394379c35b91b8a2b33'}}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def normalized(data):
    return digest(data.replace(b"\r\n", b"\n"))


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--local-payload", type=Path, help="Use a local payload directory for offline installation")
    args=parser.parse_args()
    root=Path.cwd()
    print("HiLily Zhengchen V1.1 - verified patch installer")
    if not (root/"main/CMakeLists.txt").is_file() or not (root/"sdkconfig").is_file():
        sys.exit("ERROR: Run from your existing xiaozhi-esp32 project root.")
    config=(root/"sdkconfig").read_text(encoding="utf-8", errors="replace")
    if 'CONFIG_BOARD_TYPE_ZHENGCHEN_1_54TFT_WIFI=y' not in config or 'CONFIG_IDF_TARGET="esp32s3"' not in config:
        sys.exit("ERROR: This patch is intended for Zhengchen 1.54 TFT WiFi ESP32-S3.")
    app=(root/"main/application.cc")
    if not app.is_file() or b"HiLily Zhengchen Audio+Media V1." not in app.read_bytes():
        sys.exit("ERROR: HiLily V1.0/V1.1 source was not detected.")
    if 'CONFIG_SR_WN_WN9_HILILI_TTS=y' not in config or 'CONFIG_USE_AFE_WAKE_WORD=y' not in config:
        print("WARNING: Hi Lili is not selected in sdkconfig. Select AFE WakeNet and Hi Lili in menuconfig before building.")
    conflicts=[]
    for name, info in MANIFEST.items():
        p=root/name
        if p.exists() and normalized(p.read_bytes()) not in (info["base"], info["normalized"], info.get("previous")):
            conflicts.append(name)
    if conflicts:
        print("ERROR: These files differ from the original V1.0/V1.1. Nothing was changed.")
        for name in conflicts: print("  "+name)
        sys.exit(2)
    files={}
    for name, info in MANIFEST.items():
        if args.local_payload:
            data=(args.local_payload/name).read_bytes()
        else:
            req=urllib.request.Request(BASE+name, headers={"User-Agent": "HiLily-V1.1-installer"})
            with urllib.request.urlopen(req,timeout=60) as r:
                data=r.read()
        if digest(data) != info["sha256"]:
            sys.exit("ERROR: SHA256 mismatch: "+name+"; no source changes made.")
        files[name]=data
        print("Verified: "+name)
    backup=root/(".hilily_v10_backup_"+datetime.now().strftime("%Y%m%d_%H%M%S_%f"))
    backup.mkdir()
    installed=[]
    try:
        for name, data in files.items():
            p=root/name
            old=backup/name
            old.parent.mkdir(parents=True, exist_ok=True)
            if p.exists(): shutil.copy2(p,old)
            p.parent.mkdir(parents=True, exist_ok=True)
            tmp=p.with_name(p.name+".hilily.tmp")
            try:
                tmp.write_bytes(data)
                os.replace(tmp,p)
            finally:
                if tmp.exists(): tmp.unlink()
            installed.append(name)
    except Exception:
        for name in reversed(installed):
            p=root/name
            old=backup/name
            if old.exists(): shutil.copy2(old,p)
            elif p.exists(): p.unlink()
        raise
    print("OK: 11 V1.1 files installed. Backup:", backup)
    print("GPIO, sdkconfig, NVS and partition layout were NOT changed.")
    print("Next: build and verify generated_assets.bin contains wn9_hilili_tts before flashing.")


if __name__ == "__main__":
    main()
