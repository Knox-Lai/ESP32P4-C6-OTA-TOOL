#!/bin/sh
# 固件管理基础层回归测试（宿主机跑，不依赖 ESP-IDF）
#
# fw_md5 / fw_manifest 刻意不碰 ESP 硬件：一个只算摘要，一个只处理字符串。
# 用宿主 gcc 跑比烧板子快得多，改完这两个文件先跑这个。
#
#   cd firmware && sh tools/test_fw_base/run.sh
set -e
cd "$(dirname "$0")/../.."

T=tools/test_fw_base
mkdir -p build

gcc -I"$T" -Imain -O1 -o build/_t_md5.exe  "$T/t.c"  main/fw_md5.c
gcc -I"$T" -Imain -O1 -o build/_t_mani.exe "$T/t2.c" main/fw_manifest.c main/prod_cfg.c
gcc -I"$T" -Imain -O1 -o build/_t_pick.exe "$T/t3.c" main/fw_store_pick.c
gcc -I"$T" -Imain -O1 -o build/_t_real.exe "$T/t4.c" main/fw_manifest.c main/prod_cfg.c

./build/_t_md5.exe
echo
./build/_t_mani.exe
echo
./build/_t_pick.exe
echo
./build/_t_real.exe
