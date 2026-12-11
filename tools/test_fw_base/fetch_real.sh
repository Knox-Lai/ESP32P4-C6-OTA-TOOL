#!/bin/sh
# 抓一份**真实**的 unifiedfirmwares.json 给宿主回归用（t4.c）。
#
# S3 上这份对象是 Content-Encoding: gzip 存的，而且请求 Accept-Encoding: identity
# 也照旧回压缩字节，所以拿到手必须先解压（设备端由 fw_sync.c 用 ROM 里的 tinfl 解）。
#
#   cd firmware && sh tools/test_fw_base/fetch_real.sh
set -e
cd "$(dirname "$0")/../.."

URL="https://strut-firmware.s3.us-east-2.amazonaws.com/firmwareDetails/prod/unifiedfirmwares.json"
mkdir -p build

curl -sS --max-time 30 -o build/_mani_real.json.gz "$URL"
gzip -dc build/_mani_real.json.gz > build/_mani_real_plain.json

echo "压缩：$(wc -c < build/_mani_real.json.gz) 字节"
echo "明文：$(wc -c < build/_mani_real_plain.json) 字节"
