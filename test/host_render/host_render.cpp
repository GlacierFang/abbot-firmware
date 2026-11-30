/*
 * host 侧模拟器 —— 把**固件 UI 本体**渲染出来的 LVGL 帧缓冲导出为 PNG
 *
 * 存在理由（abbot/doc + PLAN-sim-echo-architecture.md）:
 *   模拟屏不再维护一套手写 JS 界面去"复刻"固件 UI，而是**回显固件自己的输出**。
 *   本文件是这条链路的最小闭环：同一份 LVGL 8.3.11 + 同一份内嵌位图字体 +
 *   同一份 src/ui/*.cpp，在 host 上渲染成 PNG。
 *   改一行固件 UI → 这里重新编译 → PNG 立刻变。不存在第二份 UI 实现。
 *
 * 接缝在哪:
 *   src/ui/ui_display_port.cpp 的 ui_flush_cb 把像素搬运委托给
 *   hal_display_blit_rgb565(x, y, w, h, rgb565) —— UI 层不碰 SPI。
 *   所以 host 侧只需实现 hal_display_blit_rgb565 写进内存帧缓冲，
 *   **固件 UI 的绘制逻辑一行都不用改**。
 *
 * 用法:
 *   bash test/host_render/build.sh              # 编译 + 渲染 + 转 PNG
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "Arduino.h" /* host_stubs/Arduino.h */
#include "esp_heap_caps.h"

#include "board_config.h"
#include "hal_interfaces.h"
#include "lvgl.h"
#include "ui_display_port.h"
#include "ui_pages.h"
#include "ui_router.h"

/* ------------------------------------------------------------------ 帧缓冲 */

#define HOST_SCREEN_W LCD_WIDTH
#define HOST_SCREEN_H LCD_HEIGHT

/* RGB565 小端（与 LV_COLOR_16_SWAP=1 + ST7796 的写入顺序一致） */
static uint8_t s_fb[HOST_SCREEN_W * HOST_SCREEN_H * 2];
static uint32_t s_fb_touched = 0; /* 被刷过的像素数，用于自检 */

static inline void put_px(int x, int y, uint16_t rgb565)
{
    if (x < 0 || y < 0 || x >= HOST_SCREEN_W || y >= HOST_SCREEN_H) {
        return;
    }
    size_t off = ((size_t)y * HOST_SCREEN_W + (size_t)x) * 2;
    s_fb[off + 0] = (uint8_t)(rgb565 & 0xFF);
    s_fb[off + 1] = (uint8_t)(rgb565 >> 8);
    s_fb_touched++;
}

/* ------------------------------------------------------------------ HAL 桩 */

extern "C" {

/* UI 层的像素出口 —— 写进内存帧缓冲，不碰 SPI。 */
void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!pixels || w <= 0 || h <= 0) {
        return;
    }
    for (int row = 0; row < h; row++) {
        const uint16_t *src = pixels + (size_t)row * (size_t)w;
        for (int col = 0; col < w; col++) {
            put_px(x + col, y + row, src[col]);
        }
    }
}

hal_status_t hal_display_init(void) { return HAL_OK; }
hal_status_t hal_display_flush(void) { return HAL_OK; }
hal_status_t hal_display_set_backlight(uint8_t level) { (void)level; return HAL_OK; }
uint8_t hal_display_get_backlight(void) { return 3; }

} /* extern "C" */

/* LVGL 断言失败处理器（lvconf/lv_conf.h 里把 LV_ASSERT_HANDLER 指向这里） */
extern "C" void lv_host_assert_fail(const char *file, int line)
{
    fprintf(stderr, "LVGL 断言失败: %s:%d\n", file ? file : "?", line);
    fflush(stderr);
    _exit(8);
}

/* esp_heap_caps 桩的实现（host_stubs/esp_heap_caps.h 只声明，未声明 C 链接） */
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    return malloc(size);
}
void *heap_caps_realloc(void *ptr, size_t size, uint32_t caps)
{
    (void)caps;
    return realloc(ptr, size);
}
void heap_caps_free(void *ptr) { free(ptr); }
size_t heap_caps_get_free_size(uint32_t caps)
{
    (void)caps;
    return 32u * 1024u * 1024u;
}

/* ------------------------------------------------------------------ Arduino 桩实现 */

bool psramFound(void) { return false; } /* 无 PSRAM → 走 SRAM 分支 */

/* 真实单调时钟 —— 固件里的超时/长按计时都读 millis()，
 * 用假计数器会让「60 秒无操作退出」这类逻辑永远不触发。 */
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

unsigned long millis(void)
{
    static uint64_t s_boot = 0;
    uint64_t n = now_ms();
    if (s_boot == 0) {
        s_boot = n;
    }
    return (unsigned long)(n - s_boot);
}
void delay(unsigned long ms) { (void)ms; }
uint32_t esp_get_free_heap_size(void) { return 200u * 1024u; }
uint32_t esp_get_minimum_free_heap_size(void) { return 150u * 1024u; }

/* ------------------------------------------------------------------ 死转看门狗 */

/*
 * LVGL 8 的 LV_ASSERT_HANDLER 默认 while(1)，加上固件 lv_conf.h 里 LV_USE_LOG 0，
 * 任何失败都会**静默死转**。host 渲染绝不允许挂住构建 —— 这里装一个看门狗，
 * 到点就把真实调用栈打出来（配合 -g / -rdynamic，符号名是准的）。
 */
static void host_watchdog(int)
{
    void *frames[64];
    int n = backtrace(frames, 64);
    fprintf(stderr, "\n=== host_render 看门狗触发：疑似死转，真实调用栈 ===\n");
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    fprintf(stderr, "=== 栈结束 ===\n");
    _exit(9);
}

static void host_install_watchdog(unsigned seconds)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = host_watchdog;
    sigaction(SIGALRM, &sa, nullptr);
    alarm(seconds);
}

/* serve 模式下不能一装就 alarm(25) —— 空闲等命令会被误杀。
 * 改成每条命令前重新武装，处理完立刻解除。 */
static void host_arm_watchdog(unsigned seconds)
{
    alarm(seconds);
}
static void host_disarm_watchdog(void)
{
    alarm(0);
}

/* ------------------------------------------------------------------ 对象树自检 */

static void dump_top(lv_obj_t * root, const char * tag)
{
    uint32_t n = lv_obj_get_child_cnt(root);
    fprintf(stderr, "--- %s: root %dx%d, 顶层子节点 %u 个 ---\n", tag,
            (int)lv_obj_get_width(root), (int)lv_obj_get_height(root), n);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        fprintf(stderr, "  [%2u] hidden=%d size=%dx%d children=%u\n", i,
                lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN) ? 1 : 0,
                (int)lv_obj_get_width(c), (int)lv_obj_get_height(c),
                lv_obj_get_child_cnt(c));
    }
}

/* ------------------------------------------------------------------ 渲染主流程 */

static void dump_raw(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "host_render: 无法写 %s\n", path);
        exit(2);
    }
    fwrite(s_fb, 1, sizeof(s_fb), f);
    fclose(f);
    fprintf(stderr, "host_render: 帧缓冲 %dx%d RGB565 → %s（被刷像素 %u）\n",
            HOST_SCREEN_W, HOST_SCREEN_H, path, s_fb_touched);
}

/* ------------------------------------------------------------------ 帧通道 */

/*
 * 帧与日志必须分道：
 *   固件里的 Serial.printf（host_stubs 里映射成 printf）写的是 **stdout**，
 *   如果帧也走 stdout，二进制帧里会混进 ASCII 文本 → 浏览器看到花屏。
 *   所以：stdout 整体重定向到 stderr，帧改走**专用 fd**（客户端用 pipe 传入，
 *   fd 号由环境变量 ABBOT_FRAME_FD 指定，默认 3）。
 */
static int s_frame_fd = 3;

static void host_open_frame_channel(void)
{
    const char *env = getenv("ABBOT_FRAME_FD");
    if (env && *env) {
        s_frame_fd = (int)strtol(env, nullptr, 10);
    }
    /* 文本日志全部转到 stderr */
    dup2(STDERR_FILENO, STDOUT_FILENO);
    if (fcntl(s_frame_fd, F_GETFD) == -1) {
        fprintf(stderr, "[serve] 错误：未提供帧通道 fd %d\n", s_frame_fd);
        exit(2);
    }
}

/* 写满 n 字节才算写成功（pipe 短写是常态） */
static void host_write_frame(const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(s_frame_fd, p, n);
        if (w <= 0) {
            fprintf(stderr, "[serve] 帧写入失败\n");
            exit(3);
        }
        p += w;
        n -= (size_t)w;
    }
}

/*
 * 迁移期回显协议（stdin 命令 → stdout 帧）:
 *   stdin 每行一条命令；处理完立刻把**一整帧** RGB565（320*480*2 字节）写到 stdout。
 *   固定长度 → 服务端按长度读，永远不会错位；调试信息一律走 stderr。
 *
 *   gesture CLICK|UP|DOWN|LEFT|RIGHT|LONG   注入固件自己的手势入口
 *                                           ui_router_handle_gesture()
 *   tick                                    只推进时间并重绘
 *   quit                                    退出
 *
 * 注意：手势注入点是**固件源码里的真入口**，不是另写一套导航逻辑。
 * 摇杆/键盘最终都汇到同一个 ui_router_handle_gesture()。
 */
static bool gesture_from_name(const char *name, ui_gesture_t *out)
{
    if (!name) {
        return false;
    }
    if (strcmp(name, "CLICK") == 0) { *out = GESTURE_CLICK; return true; }
    if (strcmp(name, "UP") == 0)    { *out = GESTURE_UP;    return true; }
    if (strcmp(name, "DOWN") == 0)  { *out = GESTURE_DOWN;  return true; }
    if (strcmp(name, "LEFT") == 0)  { *out = GESTURE_LEFT;  return true; }
    if (strcmp(name, "RIGHT") == 0) { *out = GESTURE_RIGHT; return true; }
    if (strcmp(name, "LONG") == 0)  { *out = GESTURE_LONG;  return true; }
    return false;
}

static int host_serve_loop(void)
{
    char line[64];
    uint64_t last_tick = now_ms();

    fprintf(stderr, "[serve] 就绪，等命令（gesture/tick/quit）\n");
    fflush(stderr);

    /* 先出一帧：客户端拿到第一帧就能显示，不靠命令触发。
     * 协议约定：**每条命令对应一帧**，客户端按固定长度读，永远不会错位。 */
    host_write_frame(s_fb, sizeof(s_fb));

    while (fgets(line, sizeof(line), stdin) != NULL) {
        char cmd[32] = {0};
        char arg[32] = {0};
        int n = sscanf(line, "%31s %31s", cmd, arg);
        if (n < 1) {
            continue;
        }
        if (strcmp(cmd, "quit") == 0) {
            break;
        }

        host_arm_watchdog(10);

        if (strcmp(cmd, "gesture") == 0) {
            ui_gesture_t g = GESTURE_NONE;
            if (!gesture_from_name(arg, &g)) {
                fprintf(stderr, "[serve] 未知手势: %s\n", arg);
                host_disarm_watchdog();
                continue;
            }
            ui_router_handle_gesture(g);
        }

        /* 让固件自己的时间线往前走：lv_tick 推进 + ui_router 周期任务 */
        uint64_t t = now_ms();
        uint64_t delta = t - last_tick;
        if (delta > 0) {
            lv_tick_inc((uint32_t)delta);
            last_tick = t;
        }
        ui_router_tick();
        for (int i = 0; i < 6; i++) {
            lv_timer_handler();
        }
        /* 强制同步重绘: lv_timer_handler 里的刷新定时器默认 ~30ms 才跑一次，
         * 连续两条命令落在同一毫秒内时不会触发 → 画面不更新。
         * lv_refr_now 立即把脏区画完，回显才是即时的。 */
        lv_refr_now(NULL);

        /* 出一帧 */
        host_write_frame(s_fb, sizeof(s_fb));

        host_disarm_watchdog();
    }
    return 0;
}

int main(int argc, char **argv)
{
    bool serve = false;
    bool verbose = false;
    const char *out_raw = "/tmp/abbot_host_home.rgb565";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--serve") == 0) {
            serve = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else {
            out_raw = argv[i];
        }
    }

    if (!serve) {
        host_install_watchdog(25);
    } else {
        /* serve 模式：只装 handler，不装固定 alarm —— 空闲等命令不该被杀。
         * 每条命令前重新武装（host_arm_watchdog）。 */
        host_install_watchdog(0);
        host_open_frame_channel();
    }

    fprintf(stderr, "[stage] 1 ui_display_port_init\n");
    /* 1. 起 LVGL 显示口（固件原文件，只把 flush 目标换成内存帧缓冲） */
    ui_display_port_init();

    fprintf(stderr, "[stage] 2 lv_scr_act\n");
    /* 2. 用**当前活动屏幕**当页面根容器 —— 与固件 ui_router_init() 完全一致
     *    （ui_router.cpp:1090 就是 lv_scr_act() → ui_pages_init(scr)）。
     *    注意: 不能用 lv_obj_create(NULL) —— LVGL 8 里那是**新建一块屏**，
     *    不是活动屏，页面挂在上面永远不会被渲染（表现为全屏单色）。
     */
    lv_obj_t *root = lv_scr_act();
    lv_obj_set_size(root, HOST_SCREEN_W, HOST_SCREEN_H);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    fprintf(stderr, "[stage] 3 ui_pages_init\n");
    ui_pages_init(root);

    fprintf(stderr, "[stage] 3.5 对象树（ui_pages_init 后）\n");
    if (verbose) {
        dump_top(root, "after ui_pages_init");
    }

    fprintf(stderr, "[stage] 4 ui_router_go(HOME)\n");
    ui_router_go(PAGE_HOME);

    fprintf(stderr, "[stage] 4.5 对象树（router_go 后）\n");
    if (verbose) {
        dump_top(root, "after ui_router_go");
    }

    fprintf(stderr, "[stage] 5 lv_timer_handler loop\n");
    /* 3. 跑若干帧，让 LVGL 完成布局与绘制 */
    for (int i = 0; i < 12; i++) {
        lv_timer_handler();
        lv_tick_inc(20);
    }
    fprintf(stderr, "[stage] 6 dump\n");

    if (serve) {
        return host_serve_loop();
    }

    dump_raw(out_raw);

    if (s_fb_touched == 0) {
        fprintf(stderr, "host_render: 失败 —— 一像素都没刷出来\n");
        return 3;
    }
    return 0;
}
