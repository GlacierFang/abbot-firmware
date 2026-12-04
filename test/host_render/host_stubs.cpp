/*
 * host 渲染器的硬件侧桩 —— 让**固件 UI 本体**能在 host 上链接并渲染
 *
 * 定位（PLAN-sim-echo-architecture.md）：
 *   固件 UI 代码（src/ui/*.cpp）**一行不改**，在 host 上跑。
 *   这里只补上固件里那些"硬件/网络侧"的实现 —— 它们在真机上是 ESP32 驱动，
 *   在 host 上换成假实现。UI 的绘制逻辑完全不参与这些函数。
 *
 * 原则：
 *   - 只实现"UI 会调用到"的函数签名，与固件头文件一致。
 *   - 假实现返回安全的默认值（不崩、不越界）。
 *   - 若某个函数 UI 根本不会调，**不要写** —— 链接器会告诉你缺什么。
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Arduino.h"
#include "esp_heap_caps.h"

#include "hal_interfaces.h"
#include "hal_shared.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "storage_io.h"
#include "ota_client.h"
#include "voice_capture.h"
#include "net_client.h"
#include "sim_state.h"

/* ------------------------------------------------------------------ Arduino 桩 */

StubSerial Serial;

size_t StubSerial::printf(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int n = vprintf(format, ap);
    va_end(ap);
    return (size_t)n;
}
size_t StubSerial::print(const char *s) { return fputs(s, stdout), strlen(s); }
size_t StubSerial::print(unsigned long n) { return printf("%lu", n); }

/* ------------------------------------------------------------------ HAL 桩 */

hal_status_t hal_audio_init(void) { return HAL_OK; }
hal_status_t hal_audio_start_record(void) { return HAL_OK; }
hal_status_t hal_audio_stop_record(void) { return HAL_OK; }
hal_status_t hal_audio_play_wav_file(const char *path) { (void)path; return HAL_OK; }
hal_status_t hal_audio_set_volume(uint8_t level) { (void)level; return HAL_OK; }
hal_status_t hal_audio_stop_playback(void) { return HAL_OK; }
hal_status_t hal_audio_play_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    (void)freq_hz; (void)duration_ms; return HAL_OK;
}
hal_status_t hal_audio_request_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    (void)freq_hz; (void)duration_ms; return HAL_OK;
}

hal_status_t hal_joystick_init(void) { return HAL_OK; }
hal_status_t hal_joystick_poll(void) { return HAL_OK; }

hal_status_t hal_power_init(void) { return HAL_OK; }
hal_status_t hal_power_read_battery(float *out_volts, uint8_t *out_soc)
{
    if (out_volts) *out_volts = 4.0f;
    if (out_soc) *out_soc = 80;
    return HAL_OK;
}
hal_status_t hal_power_enter_light_sleep(void) { return HAL_OK; }
hal_status_t hal_power_enter_deep_sleep(void) { return HAL_OK; }
hal_status_t hal_recover_after_sleep(void) { return HAL_OK; }
hal_status_t hal_display_fade_out_backlight(uint16_t steps) { (void)steps; return HAL_OK; }

hal_status_t hal_storage_init_and_scaffold(void) { return HAL_OK; }
hal_status_t hal_storage_get_file_size(const char *path, uint32_t *out_size)
{
    (void)path;
    if (out_size) *out_size = 0;
    return HAL_OK;
}
hal_status_t hal_storage_read_range(const char *path, uint32_t offset, void *buf, uint32_t len, uint32_t *out_read)
{
    (void)path; (void)offset; (void)buf; (void)len;
    if (out_read) *out_read = 0;
    return HAL_OK;
}
hal_status_t hal_storage_read_text(const char *path, char *buf, uint32_t max_len, uint32_t *out_len)
{
    (void)path;
    if (buf && max_len) buf[0] = '\0';
    if (out_len) *out_len = 0;
    return HAL_OK;
}
hal_status_t hal_storage_atomic_write_text(const char *path, const char *text, uint32_t len)
{
    (void)path; (void)text; (void)len;
    return HAL_OK;
}
hal_status_t hal_storage_list_files(const char *dir_path, void (*cb)(const char *name, void *ctx), void *ctx)
{
    (void)dir_path; (void)cb; (void)ctx;
    return HAL_OK;
}
hal_status_t hal_storage_delete_file(const char *path) { (void)path; return HAL_OK; }
hal_status_t hal_storage_get_dir_usage(const char *dir_path, uint64_t *out_bytes)
{
    (void)dir_path;
    if (out_bytes) *out_bytes = 0;
    return HAL_OK;
}
hal_status_t hal_storage_get_file_mtime(const char *path, uint32_t *out_epoch)
{
    (void)path;
    if (out_epoch) *out_epoch = 0;
    return HAL_OK;
}
bool hal_storage_is_mounted(void) { return true; }

/* ------------------------------------------------------------------ FreeRTOS 桩 */

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size)
{
    (void)length; (void)item_size;
    return (QueueHandle_t)calloc(1, sizeof(void *));
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)q; (void)item; (void)wait;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)q; (void)item; (void)wait;
    return pdFALSE;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (SemaphoreHandle_t)calloc(1, 4); }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)calloc(1, 4); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait) { (void)s; (void)wait; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }

/* ------------------------------------------------------------------ 存储/OTA/录音桩 */

QueueHandle_t hal_storage_req_queue(void) { return (QueueHandle_t)calloc(1, sizeof(void *)); }

void ota_get_status(ota_status_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
}

/* 录音 —— host 侧永远不真录，但签名要与固件一致 */
bool voice_capture_start(const voice_context_t *ctx) { (void)ctx; return true; }
void voice_capture_stop(void) {}
void voice_capture_cancel(void) {}
bool voice_capture_busy(void) { return false; }
uint32_t voice_capture_elapsed_ms(void) { return 0; }
uint8_t voice_capture_level(void) { return 0; }

/* 网络状态 —— host 侧返回"未配网"的稳态，让首页进正常分支 */
bool net_wifi_get_saved_ssid(char *out, size_t cap)
{
    if (out && cap) out[0] = '\0';
    return false;
}
bool net_is_paired(void) { return false; }
uint32_t net_wifi_connect_result_seq(void) { return 0; }
int net_wifi_connect_result(void) { return 0; }
void net_wifi_request_scan(void) {}
int net_wifi_service_scan(void) { return 0; }
int net_wifi_get_cached_scan(struct WifiApInfo *out, int max_count)
{
    (void)out; (void)max_count;
    return 0;
}
bool net_wifi_scan_cache_ready(void) { return false; }
uint32_t net_wifi_scan_seq(void) { return 0; }
bool net_wifi_submit_connect(const char *ssid, const char *password)
{
    (void)ssid; (void)password;
    return true;
}
bool net_clock_set_manual(int year, int month, int day, int hour, int minute)
{
    (void)year; (void)month; (void)day; (void)hour; (void)minute;
    return true;
}
/* ---- 模拟设备的自身状态（WiFi / 电量）----
 *
 * 真机上这份快照由网络任务写（`net_poll_device_status()`，src/net/net_api.cpp:725），
 * 但 host / WASM 根本没编 net_api.cpp —— 整个 net 层被本文件替代。
 * 所以「设备自身状态」由 sim_state.h 承担：宿主写、这里读。
 *
 * 返回 true = 有一份有效快照（UI 会用它更新顶栏）。
 * 返回 false = 快照无效，UI 沿用上一份（与真机撞上写入时同义）。
 */
bool net_get_device_status(net_device_status_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    char ssid[33] = { 0 };
    int connected = sim_state_get_wifi(ssid, (int)sizeof(ssid));
    /* WifiConnState 的数值与 wifi_model.c 的 WIFI_CHIP_* 一致（0..3 对齐），
     * 固件那边直接把它喂给 wifi_model_format_chip()，不在这里翻译文案。 */
    out->wifi_state = connected ? 3 /* WIFI_STATE_CONNECTED */ : 0 /* WIFI_STATE_DISCONNECTED */;
    memcpy(out->ssid, ssid, sizeof(out->ssid));
    out->battery_soc = sim_state_battery_soc();
    return true;
}
void voice_capture_interrupt(void) {}

QueueHandle_t hal_net_request_queue(void) { return (QueueHandle_t)calloc(1, sizeof(void *)); }

hal_status_t hal_photo_request_submit(const char *session_id, uint8_t want_uxga, uint8_t with_voice,
                                      const char *pack_id, const char *card_id)
{
    (void)session_id; (void)want_uxga; (void)with_voice; (void)pack_id; (void)card_id;
    return HAL_OK;
}

/* ------------------------------------------------------------------ 协议层桩 */

/* net_req.c 的真实实现要用 net_client.c 的 base64（mbedtls 依赖太重，不进 host）。
 * 只在**上行编码**路径用到；下行解析（nr_parse_weather / nr_parse_solve_result）
 * 走的是 net_req.c 自己的 JSON 解析，**真实实现已在 build.sh 里编入**。 */
nc_status_t nc_base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap, size_t *out_len)
{
    (void)in; (void)len;
    if (out && out_cap) out[0] = '\0';
    if (out_len) *out_len = 0;
    return NC_OK;
}

/* ------------------------------------------------------------------ 网络桩 */

#include "net_api.h"

void net_wifi_request_shutdown(void) {}
bool net_clock_is_unverified(void) { return false; }

/* ------------------------------------------------------------------ 模拟设备状态
 *
 * 「模拟屏顶栏的 WiFi 格」代表**模拟屏到服务端这段链路**：
 * 浏览器能取到心跳应答 = 这段链路通。
 *
 * 默认未连接 —— 与改动前的画面完全一致；宿主显式设置后才变「已连接」。
 */
static int s_sim_wifi_connected = 0;
static char s_sim_wifi_ssid[33] = { 0 };

void sim_state_set_wifi(int connected, const char *ssid)
{
    s_sim_wifi_connected = connected ? 1 : 0;
    if (ssid == NULL) {
        s_sim_wifi_ssid[0] = '\0';
        return;
    }
    size_t n = strlen(ssid);
    if (n >= sizeof(s_sim_wifi_ssid)) {
        n = sizeof(s_sim_wifi_ssid) - 1;
    }
    memcpy(s_sim_wifi_ssid, ssid, n);
    s_sim_wifi_ssid[n] = '\0';
}

int sim_state_get_wifi(char *out_ssid, int out_cap)
{
    if (out_ssid != NULL && out_cap > 0) {
        size_t n = strlen(s_sim_wifi_ssid);
        if (n >= (size_t)out_cap) {
            n = (size_t)out_cap - 1;
        }
        memcpy(out_ssid, s_sim_wifi_ssid, n);
        out_ssid[n] = '\0';
    }
    return s_sim_wifi_connected;
}

int sim_state_battery_soc(void)
{
    /* 与 hal_power_read_battery() 桩返回的 soc 一致（80）——
     * 真机上电量走 I2C，host 侧没有那根总线。 */
    return 80;
}
