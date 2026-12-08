import os, subprocess, sys

ROOT = r"C:\Users\12984\Documents\AI\TaskbarLabelPicker\native-v2"
LX_WEB = r"C:\Users\12984\Documents\AI\LixingComponents\web"
SUPPORT_ASSETS = r"C:\Users\12984\Documents\AI\SoftwareCompany\templates\public-software\support\assets"
OUT = os.path.join(ROOT, "build")
os.makedirs(OUT, exist_ok=True)
ddf_path = os.path.join(OUT, "payload.ddf")

files = [
    (os.path.join(OUT, "taskbar-hook.dll"), "taskbar-hook.dll"),
    (os.path.join(ROOT, "app", "ui.html"), "ui.html"),
    (os.path.join(LX_WEB, "tokens.css"), "tokens.css"),
    (os.path.join(LX_WEB, "components.css"), "components.css"),
    (os.path.join(LX_WEB, "components.js"), "components.js"),
    (os.path.join(LX_WEB, "motion.js"), "motion.js"),
    (os.path.join(SUPPORT_ASSETS, "alipay-code.png"), "alipay-code.png"),
    (os.path.join(SUPPORT_ASSETS, "alipay-marks.png"), "alipay-marks.png"),
    (os.path.join(SUPPORT_ASSETS, "wechat-code.png"), "wechat-code.png"),
    (os.path.join(SUPPORT_ASSETS, "wechat-marks.png"), "wechat-marks.png"),
]

lines = [
    ".OPTION EXPLICIT",
    ".Set CabinetNameTemplate=payload.cab",
    f'.Set DiskDirectoryTemplate="{OUT}"',
    ".Set CompressionType=LZX",
    ".Set CompressionMemory=21",
    ".Set Cabinet=on",
    ".Set Compress=on",
    ".Set MaxDiskSize=0",
]
for src, dst in files:
    if not os.path.exists(src):
        print(f"MISSING: {src}", file=sys.stderr)
        sys.exit(1)
    lines.append(f'"{src}" "{dst}"')

with open(ddf_path, "w", encoding="ascii", errors="ignore") as f:
    f.write("\n".join(lines) + "\n")

rc = subprocess.call(["makecab.exe", "/V0", "/F", ddf_path])
sys.exit(rc)
