#!/usr/bin/env bash
# host 渲染器构建 —— 把固件 UI 本体编译到 host，渲染出 PNG
#
# 为什么需要它（PLAN-sim-echo-architecture.md）:
#   模拟屏要"回显固件"，就必须能**在无硬件时把固件 UI 编译并跑起来**。
#   本脚本是这件事的门禁 + 原型:
#     1. 编译 gate —— src/ui/*.cpp 必须在 host 目标编译通过。
#        只要有人往 UI 里塞只能跑在 ESP32 上的代码，这里立刻红。
#        这条守住"模拟屏永远可构建"这一架构不变式。
#     2. 渲染 —— 用同一份 LVGL + 同一份固件 UI 出帧 PNG，供人眼审阅。
#
# 关键点: 固件的 UI 绘制逻辑**一行不改**。接缝是 ui_display_port.cpp 的
#   ui_flush_cb → hal_display_blit_rgb565()，host 侧实现它写内存帧缓冲。
#
# 配置一致性（必须守住）:
#   host 与真机用**同一个** LVGL 配置。host 只是额外打开了日志、让断言可诊断地退出，
#   这两项不参与任何渲染计算 → host 出图与真机出图仍逐像素一致。
#   见 test/host_render/lvconf/lv_conf.h。
#
# 用法:
#   bash test/host_render/build.sh
# 产物:
#   test/host_render/build/host_render   host 渲染器可执行文件（服务端要跑它）
#   /tmp/abbot_host_home.rgb565          原始 RGB565 帧
#   /tmp/abbot_host_home.png              转换后的 PNG
set -euo pipefail

cd "$(dirname "$0")/../.."
ROOT=$(pwd)
# 产物目录放仓库内（不是 /tmp）——
#   服务端默认从这里找可执行文件（server/app/main.py 的 ABBOT_HOST_RENDER_BIN 默认值），
#   /tmp 会被重启清空，两边路径不一致就会变成「固件回显未就绪」。
OUT=${OUT:-$ROOT/test/host_render/build}
LVGL_DIR=${LVGL_DIR:-/tmp/lvgl83}
PNG_OUT=${PNG_OUT:-/tmp/abbot_host_home.png}
RAW_OUT=${RAW_OUT:-/tmp/abbot_host_home.rgb565}
LVGL_CACHE_DIR=${LVGL_CACHE_DIR:-/tmp/abbot_lvgl_cache}

if [ ! -f "$LVGL_DIR/lvgl.h" ]; then
    echo "缺少 LVGL 源码: $LVGL_DIR" >&2
    echo "获取方式: git clone --depth 1 --branch release/v8.3 git@github.com:lvgl/lvgl.git $LVGL_DIR" >&2
    exit 1
fi

rm -rf "$OUT"
mkdir -p "$OUT" "$LVGL_CACHE_DIR"

# --- 编译参数 ---------------------------------------------------------------
# -g: 死转时能拿到真实调用栈（符号名比无调试信息时准确得多）
# -w: LVGL 自身警告与本项目无关，不让它们淹没真正的错误
CFLAGS_COMMON="-O1 -g -w -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE"
# lvconf 目录放在最前 → LVGL 的 `#include "lv_conf.h"` 命中 host 包装层，
# 它再包含固件的 include/lv_conf.h（唯一像素配置来源）。
# -I$ROOT/test/host_render/stubs: host 专用的**类型桩**目录（目前只有 mbedtls/sha256.h）。
#   为什么要它: include/ota_client.h 会 `#include <mbedtls/sha256.h>` 拿上下文类型。
#   真实 mbedtls 是系统包 —— 开发机碰巧装了，CI runner 没装，
#   门禁就会因为「这台机器装了什么」变红，而不是因为「代码对不对」变红。
#   host 侧不调用任何 mbedtls 函数（见 stubs/mbedtls/sha256.h 注释），
#   用类型桩把这条环境依赖彻底摘掉，host 构建自此是**自足的**。
#   注意它必须在 $ROOT/test/host_stubs **之后**:
#   test/host_stubs 被 host_check_arduino.sh 与真实 mbedtls 单测共用，
#   那些要**真的** mbedtls；桩只对本目录生效，作用范围最小。
INCLUDES="-I$ROOT/test/host_render/lvconf -I$ROOT/include -I$ROOT/src -I$ROOT/test/host_stubs -I$ROOT/test/host_render/stubs -I$LVGL_DIR"

# 校验 mbedtls/sha256.h 命中的是**仓内桩**，不是系统包。
# 命中系统包 = 有人往 -I 顺序里塞了东西，host 构建会重新依赖开发机环境。
# 用 -M 拿依赖清单（纯路径，无行标记），再取出该头文件的实际路径。
RESOLVED_SHA256=$(gcc -M -x c++ -DLV_CONF_INCLUDE_SIMPLE $INCLUDES - 2>/dev/null <<'PROBE' \
    | tr ' ' '\n' | sed 's/\\$//' | grep -m1 'mbedtls/sha256\.h' || true
#include <mbedtls/sha256.h>
PROBE
)
case "$RESOLVED_SHA256" in
    "$ROOT/test/host_render/stubs/"*) : ;;
    *)
        echo "mbedtls/sha256.h 未命中仓内桩，实际解析到: ${RESOLVED_SHA256:-<解析失败>}" >&2
        echo "host 构建会重新依赖系统 mbedtls —— 门禁的成败会被机器状态左右。已中止。" >&2
        exit 3
        ;;
esac
echo "mbedtls/sha256.h → 仓内桩 (${RESOLVED_SHA256#"$ROOT"/})"

# 缓存有效性: 编译参数**或 lv_conf 内容**变了必须重编。
# 否则 LVGL 的 .o 会带着旧配置（旧的 LV_MEM_CUSTOM / LV_ASSERT_HANDLER / LV_USE_LOG），
# 与应用侧对不上 —— 这种不一致表现为"断言死转、且没有任何日志"，极难定位。
STAMP="$LVGL_CACHE_DIR/.flags"
CONF_HASH=$(md5sum "$ROOT/test/host_render/lvconf/lv_conf.h" "$ROOT/include/lv_conf.h" | md5sum | cut -d' ' -f1)
NEW_STAMP=$(printf '%s\n%s\n%s\n' "$CFLAGS_COMMON" "$INCLUDES" "$CONF_HASH" | md5sum | cut -d' ' -f1)
if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" != "$NEW_STAMP" ]; then
    echo "编译参数或 lv_conf 变化 → 清空 LVGL 对象缓存"
    rm -f "$LVGL_CACHE_DIR"/lvgl_*.o
fi
printf '%s' "$NEW_STAMP" > "$STAMP"

echo "=== 1/3 编译 LVGL 8.3.11（host 目标）==="
mapfile -t LVGL_SRC < <(find "$LVGL_DIR/src" -name '*.c' | sort)
echo "LVGL 源文件 ${#LVGL_SRC[@]} 个（缓存目录 $LVGL_CACHE_DIR）"

# LVGL 自己的源用 gcc 编（纯 C）
for f in "${LVGL_SRC[@]}"; do
    o="$LVGL_CACHE_DIR/lvgl_$(echo "${f#$LVGL_DIR/}" | tr '/' '_').o"
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
        gcc -c $CFLAGS_COMMON $INCLUDES "$f" -o "$o"
    fi
done
echo "LVGL 编译完成"

echo "=== 2/3 编译固件 UI 源码（同一份 src/ui/*.cpp）==="
# 这些是**固件本体的 UI 文件**，不是副本。
UI_CPP=(
    src/ui/ui_pages.cpp
    src/ui/ui_router.cpp
    src/ui/ui_display_port.cpp
    src/ui/ui_data.c
    src/ui/keypad_editor.c
    src/ui/ui_book_guard.c
    src/ui/ui_shutdown.cpp
    src/ui/ui_shutdown_state.c
    src/ui/ui_weather.c
    src/ui/ui_ota_page.cpp
    src/ui/ui_boot_screen.cpp
    src/ui/ui_error.cpp
    src/ui/unibg.c
    src/ui/home_icons.c
    src/ui/wifi_bg.c
    src/ui/boot_image.c
    src/ui/fonts/ui_font_cn_12.c
    src/ui/fonts/ui_font_cn_16.c
    src/ui/fonts/ui_font_cn_20.c
    # 纯 C 的协议解析层 —— **真实实现直接编入**，不打桩。
    # UI 通过 nr_parse_weather / nr_parse_solve_result 拿数据，
    # 这里打桩等于伪造协议，host 渲染出来的页面会跟真机不一致。
    src/net/net_req.c
    src/net/wifi_model.c
)
for f in "${UI_CPP[@]}"; do
    [ -f "$f" ] || { echo "缺少 UI 源文件: $f" >&2; exit 1; }
done

OBJS=()
for f in "${UI_CPP[@]}"; do
    o="$OUT/ui_$(echo "$f" | tr '/' '_').o"
    # .c 必须用 gcc 编（当 C++ 编会 name mangling，与 extern "C" 头对不上）
    case "$f" in
        *.c)  gcc -c $CFLAGS_COMMON $INCLUDES "$f" -o "$o" ;;
        *)    g++ -c $CFLAGS_COMMON $INCLUDES "$f" -o "$o" ;;
    esac
    OBJS+=("$o")
done
echo "固件 UI 编译完成（${#UI_CPP[@]} 个文件）"

echo "=== 3/3 链接 host 渲染器并出图 ==="
g++ -c $CFLAGS_COMMON $INCLUDES test/host_render/host_stubs.cpp -o "$OUT/host_stubs.o"
g++ -c $CFLAGS_COMMON $INCLUDES test/host_render/host_render.cpp -o "$OUT/host_render.o"
# -rdynamic: 死转时 backtrace 能打出函数名
g++ -rdynamic "$OUT/host_render.o" "$OUT/host_stubs.o" "${OBJS[@]}" "$LVGL_CACHE_DIR"/lvgl_*.o -o "$OUT/host_render" -lm
echo "链接完成"

# 超时保护：host 渲染绝不允许挂住整个构建
timeout 90 "$OUT/host_render" "$RAW_OUT" || {
    echo "host_render 失败或超时（exit=$?）" >&2
    exit 4
}

python3 - "$PNG_OUT" "$RAW_OUT" <<'PY'
import struct, sys, zlib
out, raw_path = sys.argv[1], sys.argv[2]
W, H = 320, 480
raw = open(raw_path, 'rb').read()
assert len(raw) == W * H * 2, f"帧缓冲长度异常: {len(raw)}"
# 字节序（必须与固件一致）:
#   固件 lv_conf.h 是 LV_COLOR_DEPTH 16 + LV_COLOR_16_SWAP 1 ——
#   ST7796 走 SPI 是 MSB 先行，所以 LVGL 缓冲区里存的是**字节交换过的 RGB565**，
#   也就是上屏时直接按 byte0,byte1 送出去正好是 RGB565 的高字节、低字节。
#   下面直接按线序解码: byte0 = RRRRR GGG(高3位), byte1 = GGG(低3位) BBBBB
rows = []
for y in range(H):
    rows.append(b'\x00')
    line = raw[y*W*2:(y+1)*W*2]
    px = bytearray()
    for x in range(W):
        b0 = line[x*2]; b1 = line[x*2+1]
        r = (b0 >> 3) & 0x1F
        g = ((b0 & 0x07) << 3) | ((b1 >> 5) & 0x07)
        b = b1 & 0x1F
        px += bytes(((r*255)//31, (g*255)//63, (b*255)//31))
    rows.append(bytes(px))
data = b''.join(rows)
def chunk(t, d):
    c = t + d
    return struct.pack('>I', len(d)) + c + struct.pack('>I', zlib.crc32(c) & 0xffffffff)
png = (b'\x89PNG\r\n\x1a\n'
       + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))
       + chunk(b'IDAT', zlib.compress(data, 9))
       + chunk(b'IEND', b''))
open(out, 'wb').write(png)
print(f"PNG → {out}  ({W}x{H})")
PY

echo
echo "完成。产物: $PNG_OUT"
