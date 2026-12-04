#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把一次编译产物里「需要烧进 Flash」的那几个 bin 汇总到一个文件夹，
顺带生成 Flash Download Tool 用的地址表和一份单文件整片镜像。

用法（在 firmware 目录下）：
    python tools/pack_flash.py

输出：
    dist/<版本>/bootloader.bin               0x2000
    dist/<版本>/partition-table.bin          0x10000
    dist/<版本>/ota_data_initial.bin         0x17000   （可选，见说明）
    dist/<版本>/esp32p4_otatool_<版本>.bin   0x20000   （应用本体，与 OTA 上传同名）
    dist/<版本>/merged.bin                   0x0       （上面四个拼好的整片镜像）
    dist/<版本>/flash_args                   esptool 用的参数文件
    dist/<版本>/烧录说明.txt                  Flash Download Tool 的填法

为什么以 build/flasher_args.json 为准：
    各分区的偏移是 IDF 构建时按 partitions_p4.csv 算出来的，写死在脚本里迟早会
    和分区表脱节（比如以后把 ota_1 做大）。这里直接读构建产物，偏移永远同步。

为什么不 shell 调 esptool merge_bin：
    系统 Python 里通常没有 esptool（它装在 IDF 的 venv 里），脚本一换环境就废。
    merged.bin 只是「按地址填 0xFF 拼接」，头部参数已经由 bootloader.bin 自带
    （编译时就是 dio/80m/16MB），自己拼零依赖且结果一致。
"""

from __future__ import annotations

import json
import os
import re
import shutil
import sys
from pathlib import Path

# Flash Download Tool 里看到的文件名，越短越不容易选错。
# 只有应用本体例外：它要带版本号（<工程名>_<版本>.bin），见 main() 里 app_rel 那段。
NICE_NAME = {
    "bootloader/bootloader.bin": "bootloader.bin",
    "partition_table/partition-table.bin": "partition-table.bin",
    "ota_data_initial.bin": "ota_data_initial.bin",
}

# 这些是「整片镜像」的起点，merged.bin 从 0x0 开始铺
MERGE_BASE = 0x0
# 4 KB 对齐，和 Flash 扇区一致；最后不足的地方补 0xFF
ALIGN = 0x1000


def read_version(fw_dir: Path) -> str:
    """版本号从 main/app_info.h 取 —— 那才是界面和网页实际显示的那个串。"""
    src = (fw_dir / "main" / "app_info.h").read_text(encoding="utf-8")
    m = re.search(r'#define\s+APP_VERSION\s+"([^"]+)"', src)
    return m.group(1) if m else "unknown"


def main() -> int:
    fw_dir = Path(__file__).resolve().parent.parent
    build_dir = fw_dir / "build"

    args_json = build_dir / "flasher_args.json"
    if not args_json.exists():
        print(f"找不到 {args_json}，先编译一次（idf.py build）再打包。")
        return 1

    info = json.loads(args_json.read_text(encoding="utf-8"))
    flash_files: dict[str, str] = info["flash_files"]
    settings = info.get("flash_settings", {})

    version = read_version(fw_dir)
    out_dir = fw_dir / "dist" / version
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)

    # ---- 1) 拷 bin，同时记下「偏移 → 新路径」 ----
    #
    # 应用本体改名为 <工程名>_<版本>.bin，和网页 OTA 上传用的是同一个名字：
    # 手上有 v1.0.1 / v1.0.2 两个包时，光看文件名就知道该烧哪个。
    # bootloader / 分区表 / otadata 保持短名 —— Flash Download Tool 里越短越不容易点错，
    # 而且它们跟版本无关，不需要区分。
    app_rel = info["app"]["file"]

    rows: list[tuple[int, Path, int]] = []          # (offset, 新路径, 字节数)
    for off_str, rel in flash_files.items():
        src = build_dir / rel
        if not src.exists():
            print(f"缺少 {src}")
            return 1
        if rel == app_rel:
            dst = out_dir / f"{Path(rel).stem}_{version}.bin"
        else:
            dst = out_dir / NICE_NAME.get(rel, Path(rel).name)
        shutil.copy2(src, dst)
        rows.append((int(off_str, 16), dst, dst.stat().st_size))

    rows.sort()

    # 应用镜像的名字（就是工程名 .bin），说明文字里要引用它
    app_path = next(p for off, p, _ in rows if off == int(info["app"]["offset"], 16))

    # ---- 2) 拼整片镜像：从 0x0 铺到最后一个分区的末尾，空隙填 0xFF ----
    end = max(off + size for off, _, size in rows)
    end = (end + ALIGN - 1) // ALIGN * ALIGN
    img = bytearray(b"\xff" * (end - MERGE_BASE))
    for off, path, _ in rows:
        data = path.read_bytes()
        img[off - MERGE_BASE:off - MERGE_BASE + len(data)] = data

    merged = out_dir / "merged.bin"
    merged.write_bytes(img)

    # 拼错了（偏移搞反、文件放错位置）在 GUI 里是看不出来的，只能是板子不启动。
    # 这里就地验一下三处魔数：bootloader 和 app 都是 0xE9，分区表是 0xAA 0x50。
    expect = {0x2000: b"\xe9", 0x10000: b"\xaa\x50", 0x20000: b"\xe9"}
    for off, magic in expect.items():
        if off < len(img) and bytes(img[off:off + len(magic)]) != magic:
            print(f"拼接校验失败：0x{off:x} 处应为 {magic.hex()}，"
                  f"实际 {bytes(img[off:off + len(magic)]).hex()}")
            return 1

    # ---- 3) esptool 参数文件（想用命令行烧的话，@flash_args 一把梭） ----
    fa = []
    if settings:
        fa.append("--flash-mode {} --flash-freq {} --flash-size {}".format(
            settings.get("flash_mode", "dio"),
            settings.get("flash_freq", "80m"),
            settings.get("flash_size", "16MB")))
    for off, path, _ in rows:
        fa.append(f"0x{off:x} {path.name}")
    (out_dir / "flash_args").write_text("\n".join(fa) + "\n", encoding="utf-8")

    # ---- 4) 烧录说明 ----
    def kb(n: int) -> str:
        return f"{n / 1024:.0f} KB" if n < 1024 * 1024 else f"{n / 1048576:.2f} MB"

    lines = [
        "=" * 62,
        f"  固件烧录说明　{version}　（ESP32-P4 / 16 MB Flash）",
        "=" * 62,
        "",
        "【方案 A】Flash Download Tool 烧 4 个文件（推荐，便于单独替换）",
        "",
        "  选 ESP32-P4，SPI SPEED 80MHz，SPI MODE DIO，",
        "  FLASH SIZE 16MB，COM 口按实际选，BAUD 460800 或更高。",
        "",
        "  勾选  地址        文件名",
        "  ────  ──────────  ──────────────────────",
    ]
    for off, path, size in rows:
        lines.append(f"    √   0x{off:<8x}  {path.name:<32} ({kb(size)})")
    lines += [
        "",
        "  注意：ota_data_initial.bin 可以只烧一次。全新板子不烧它也能启动",
        "        （otadata 为空时 bootloader 自动回落到 ota_0），但烧了更干净，",
        "        且能保证第一次 OTA 一定写进 ota_1。",
        "",
        "【方案 B】只烧一个文件（最省事）",
        "",
        "  选 merged.bin，地址填 0x0，其余同方案 A。",
        f"  它是上面 4 个文件按地址拼好的整片镜像（{kb(len(img))}），",
        "  一次写完 bootloader + 分区表 + otadata + 应用。",
        "",
        "【方案 C】命令行（装了 esptool 的机器）",
        "",
        "  esptool.py --chip esp32p4 -p COM3 -b 460800 \\",
        "      write_flash @flash_args",
        "",
        "【烧录参数（已写进 bin 头部，GUI 里保持一致即可）】",
        "",
    ]
    for k in ("flash_mode", "flash_freq", "flash_size"):
        if k in settings:
            lines.append(f"  {k:<12} {settings[k]}")
    lines += [
        "",
        "【烧完后】",
        "",
        "  1. 首次上电会自动格式化 storage 分区（FAT），约 1~2 秒，屏幕正常出界面；",
        "  2. 设置 → 关于，当前版本应为 " + version + "；",
        "  3. 之后本机 OTA 只上传 " + app_path.name + " 就行，不需要再动 bootloader 和分区表",
        "     （分区表、bootloader 没变的前提下）。",
        "",
        "【换过分区表的话】",
        "",
        "  必须整片擦除后再烧（Flash Download Tool 里的 ERASE 按钮，",
        "  或 esptool.py erase_flash），否则旧的分区残留会被当成有效数据。",
        "  擦除会清掉 nvs（WiFi 凭据、语言设置）和 storage（已导入的固件包）。",
        "",
    ]
    (out_dir / "烧录说明.txt").write_text("\r\n".join(lines), encoding="utf-8-sig")

    # ---- 5) 打印清单 ----
    print(f"输出目录：{out_dir}")
    print(f"{'地址':<10} {'文件':<26} {'大小':>10}  用途")
    print("-" * 72)
    purpose = {
        0x2000: "二级引导程序",
        0x10000: "分区表",
        0x17000: "OTA 槽选择记录（可只烧一次）",
        0x20000: "应用本体",
    }
    for off, path, size in rows:
        print(f"0x{off:<8x} {path.name:<32} {size:>10,}  {purpose.get(off, '')}")
    print("-" * 72)
    print(f"0x0        merged.bin                 {len(img):>10,}  上面全部拼成一片")
    print()
    print(f"版本 {version}，Flash 占用 {len(img):,} / {16 * 1024 * 1024:,} 字节")
    return 0


if __name__ == "__main__":
    sys.exit(main())
