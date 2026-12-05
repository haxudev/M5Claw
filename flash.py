# -*- coding: utf-8 -*-
"""M5Claw flash: scan port -> select -> build -> upload (Windows / Linux / macOS)"""
import os
import re
import subprocess
import sys


def find_pio():
    for candidate in (
        "pio",
        os.path.expanduser("~/.platformio-venv/bin/pio"),
        os.path.expanduser("~/.platformio/penv/bin/pio"),
    ):
        try:
            subprocess.check_output([candidate, "--version"], stderr=subprocess.STDOUT)
            return candidate
        except (OSError, subprocess.CalledProcessError):
            continue
    return None


def main():
    project_dir = os.path.dirname(os.path.abspath(__file__))
    os.chdir(project_dir)

    pio = find_pio()
    if not pio:
        print("错误: 无法找到 pio，请先安装 PlatformIO CLI")
        sys.exit(1)

    print()
    print("========================================")
    print("  M5Claw (OpenClaw ESP Node) 一键刷机")
    print("========================================")
    print()

    print("[1/4] 扫描串口...")
    raw = subprocess.check_output([pio, "device", "list"])
    try:
        out = raw.decode("utf-8")
    except UnicodeDecodeError:
        out = raw.decode("gbk", errors="replace")

    ports = sorted(
        set(
            re.findall(
                r"^(?:COM\d+|/dev/tty(?:ACM|USB)\d+|/dev/cu\.usbmodem\S+)",
                out,
                re.MULTILINE,
            )
        )
    )
    if not ports:
        print("未检测到设备串口，请连接 M5Stack Cardputer 后重试")
        sys.exit(1)

    print()
    print("检测到以下串口:")
    for i, p in enumerate(ports, 1):
        print(f"  [{i}] {p}")
    print("  [0] 退出")
    print()

    while True:
        try:
            sel = input(f"请选择端口 (1-{len(ports)}): ").strip()
        except (EOFError, KeyboardInterrupt):
            print("已取消")
            sys.exit(0)
        if sel == "0":
            print("已取消")
            sys.exit(0)
        try:
            idx = int(sel)
            if 1 <= idx <= len(ports):
                port = ports[idx - 1]
                break
        except ValueError:
            pass
        print("无效输入，请重试")

    print()
    print(f"已选择: {port}")
    print()

    erase = input("是否先擦除旧 Flash（会清除 NVS 已保存配对信息）? [y/N]: ").strip().lower()
    if erase == "y":
        print("[2/4] 清除旧固件...")
        if subprocess.run([pio, "run", "-t", "erase", "--upload-port", port]).returncode != 0:
            print("错误: 清除失败。将侧边开关拨 OFF -> 按住 G0 插 USB -> 松开 G0 进入下载模式")
            sys.exit(1)
        print("清除完成")
    else:
        print("[2/4] 保留现有 NVS，跳过全片擦除")

    print()
    print("[3/4] 编译中...")
    if subprocess.run([pio, "run"]).returncode != 0:
        print("错误: 编译失败")
        sys.exit(1)
    print("编译完成")
    print()

    print(f"[4/4] 刷入固件与 SPIFFS 到 {port} ...")
    if subprocess.run([pio, "run", "-t", "upload", "--upload-port", port]).returncode != 0:
        print("错误: 固件上传失败")
        sys.exit(1)
    if subprocess.run([pio, "run", "-t", "uploadfs", "--upload-port", port]).returncode != 0:
        print("警告: SPIFFS 上传失败")

    print()
    print("========================================")
    print("  刷机完成！打开串口监视器配对 OpenClaw:")
    print(f"  {pio} device monitor -b 115200 -p {port}")
    print("========================================")
    print()


if __name__ == "__main__":
    main()
