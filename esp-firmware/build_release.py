#!/usr/bin/env python3
import argparse
import configparser
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

parser = argparse.ArgumentParser(description="Build and rename HueMixLink e-Ink Display firmware binaries")
parser.add_argument("--run", action="store_true", help="Run 'pio run' before renaming binaries")
parser.add_argument("--envs", type=str, help="Comma-separated list of envs to process (default: default_envs)")
parser.add_argument("--clean", action="store_true", help="Clean the release folder before copying")
parser.add_argument("--release-dir", type=str, default="release", help="Output directory for renamed binaries")
args = parser.parse_args()

PIO_BUILD_DIR = Path(".pio/build")
OUT_DIR = Path(args.release_dir)
INI_FILE = Path("platformio.ini")

if args.clean and OUT_DIR.exists():
    shutil.rmtree(OUT_DIR)
OUT_DIR.mkdir(exist_ok=True)

config = configparser.ConfigParser(strict=False)
config.read(INI_FILE)


def get_platform(env_name: str) -> str:
    section = f"env:{env_name}"
    platform = config.get(section, "platform", fallback="")
    if "32" in platform.lower():
        return "esp32"
    if "8266" in platform.lower():
        return "esp8266"
    return "unknown"


def get_output_name(env_name: str, firmware_version: str) -> str:
    platform_str = get_platform(env_name)
    if "eink_display" in env_name.lower():
        return f"huemixlink-{platform_str}-eink_display-v{firmware_version}.bin"
    return f"huemixlink-{platform_str}-{env_name}-v{firmware_version}.bin"


if args.envs:
    env_list = [e.strip() for e in args.envs.split(",") if e.strip()]
else:
    default_envs_str = config.get("platformio", "default_envs", fallback="")
    env_list = [e.strip() for e in default_envs_str.splitlines() if e.strip()]

if not env_list:
    print("[!] No environments to process")
    sys.exit(1)

if args.run:
    print("[*] Running PlatformIO build...")
    command = f"pio run -j {os.cpu_count()} -e " + " -e ".join(env_list)
    subprocess.run(command, shell=True, check=True)

for env_name in env_list:
    bin_file = PIO_BUILD_DIR / env_name / "firmware.bin"
    if not bin_file.exists():
        print(f"[!] No firmware found for {env_name}")
        continue

    section = f"env:{env_name}"
    build_flags = config.get(section, "build_flags", fallback="").replace("\n", " ")
    match_version = re.search(r"-DFIRMWARE_VERSION=[^\d]*([\d.]+)", build_flags)
    firmware_version = match_version.group(1) if match_version else "0.0.0"

    out_name = get_output_name(env_name, firmware_version)
    shutil.copy(bin_file, OUT_DIR / out_name)
    print(f"✔ {out_name}")
