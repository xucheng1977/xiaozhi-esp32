#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "power_save_timer.h"
#include "led/single_led.h"
#include "assets/lang_config.h"
#include "power_manager.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>

#include <driver/rtc_io.h>
#include <esp_sleep.h>

#include <ctime>
#include <cstring>
#include <string>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "XINGZHI_CUBE_1_54TFT_WIFI"

// 项目里现成的大字号字库（xiaozhi-fonts 组件中确实存在的符号）
LV_FONT_DECLARE(font_noto_sans_basic_30_4);

// ============================================================================
// 天气模块（免 API Key）：ip-api.com 定位 -> Open-Meteo 天气（均走 HTTP）
// 后台任务定时刷新到全局缓存；UI 线程只读缓存，不阻塞显示
// ============================================================================
static std::atomic<float> g_weather_temp{0.0f};
static std::atomic<int>   g_weather_code{-1};     // WMO code，-1=未获取
static std::atomic<bool>  g_weather_ready{false};
static char g_city[32] = "北京";                 // 定位城市，定位失败时兜底

// 天气符号 + 文字（符号用 UTF-8，主题字体带中文 fallback 可显示）
// 天气文字（纯汉字，主题中文字体一定有字形；Unicode 天气符号如 ☀ 在 cbin 字库无字形会丢失）
static const char* WeatherText(int code) {
    if (code == 0) return "晴";
    if (code == 1) return "少云";
    if (code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 67) return "雨";
    if (code >= 71 && code <= 77) return "雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code >= 85 && code <= 86) return "阵雪";
    if (code >= 95) return "雷雨";
    return "天气";
}

// 用 LVGL 基本对象拼天气图标，不依赖字体字形（圆=太阳/云朵，小矩形=射线/雨丝/雪花/闪电）
static lv_obj_t* IconPart(lv_obj_t* parent, int w, int h, int radius, uint32_t color, int x, int y) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(o, LV_ALIGN_CENTER, x, y);
    return o;
}

static bool HttpGetJson(const std::string& url, std::string& out) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return false;
    auto http = network->CreateHttp(0);
    if (http == nullptr) return false;
    http->SetHeader("User-Agent", "xiaozhi-clock/1.0");
    bool ok = false;
    if (auto opened = http->Open("GET", url); opened) {
        auto code = http->GetStatusCode();
        if (code && *code == 200) {
            out = http->ReadAll();
            ok = !out.empty();
        }
    }
    http->Close();
    return ok;
}

static bool ParseLatLon(const std::string& body, double& lat, double& lon) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    cJSON* a = cJSON_GetObjectItemCaseSensitive(root, "lat");
    cJSON* o = cJSON_GetObjectItemCaseSensitive(root, "lon");
    bool ok = cJSON_IsNumber(a) && cJSON_IsNumber(o);
    if (ok) { lat = a->valuedouble; lon = o->valuedouble; }
    cJSON_Delete(root);
    return ok;
}

static bool ParseCity(const std::string& body, char* out, size_t out_size) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    cJSON* c = cJSON_GetObjectItemCaseSensitive(root, "city");
    bool ok = cJSON_IsString(c) && c->valuestring != nullptr && c->valuestring[0] != '\0';
    if (ok) snprintf(out, out_size, "%s", c->valuestring);
    cJSON_Delete(root);
    return ok;
}

// UTF-8 安全截断，防止长城市名把天气行挤出屏幕
static void CopyCityDisplay(const char* src, char* dst, size_t dst_size, int max_chars) {
    size_t i = 0, out = 0;
    int n = 0;
    while (src[i] != '\0' && n < max_chars) {
        unsigned char c = (unsigned char)src[i];
        size_t len = (c < 0x80) ? 1 : (((c & 0xE0) == 0xC0) ? 2 : (((c & 0xF0) == 0xE0) ? 3 : 4));
        if (out + len + 1 > dst_size) break;
        memcpy(dst + out, src + i, len);
        out += len;
        i += len;
        n++;
    }
    dst[out] = '\0';
}

static bool ParseWeather(const std::string& body, float& temp, int& code) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    cJSON* cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    bool ok = false;
    if (cJSON_IsObject(cur)) {
        cJSON* t = cJSON_GetObjectItemCaseSensitive(cur, "temperature_2m");
        cJSON* w = cJSON_GetObjectItemCaseSensitive(cur, "weather_code");
        if (cJSON_IsNumber(t) && cJSON_IsNumber(w)) {
            temp = (float)t->valuedouble;
            code = w->valueint;
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

static void WeatherTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(12000));  // 等 Wi-Fi 连接与校时
    double lat = 39.9042, lon = 116.4074;  // 定位失败时兜底：北京
    bool located = false;
    bool location_tried = false;   // 定位只试一次；重试时不再卡在 ip-api 上
    char url[256];

    while (true) {
        if (!located && !location_tried) {
            location_tried = true;
            std::string body;
            // 定位接口国内常不通，失败就直接用兜底坐标继续请求天气，不耽误
            if (HttpGetJson("http://ip-api.com/json/?fields=status,lat,lon,city&lang=zh-CN", body)) {
                double la, lo;
                if (ParseLatLon(body, la, lo)) {
                    lat = la; lon = lo; located = true;
                    ESP_LOGI(TAG, "Weather location: %.4f, %.4f", lat, lon);
                }
                char city[32];
                if (ParseCity(body, city, sizeof(city))) {
                    snprintf(g_city, sizeof(g_city), "%s", city);
                    ESP_LOGI(TAG, "Weather city: %s", g_city);
                }
            }
        }
        snprintf(url, sizeof(url),
                 "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
                 "&current=temperature_2m,weather_code&timezone=Asia%%2FShanghai",
                 lat, lon);
        std::string body;
        float temp = 0; int code = -1;
        if (HttpGetJson(url, body) && ParseWeather(body, temp, code)) {
            g_weather_temp.store(temp);
            g_weather_code.store(code);
            g_weather_ready.store(true);
            ESP_LOGI(TAG, "Weather updated: %.1f C, code=%d", temp, code);
        } else {
            ESP_LOGW(TAG, "Weather fetch failed (lat=%.2f lon=%.2f), retry in 20s", lat, lon);
            vTaskDelay(pdMS_TO_TICKS(20000));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(10 * 60 * 1000));  // 每 10 分钟刷新
    }
}

// ============================================================================
// 农历转换表 1900-2100（标准 lunarInfo 数据表，低位 4bit=闰月，bit16=闰月天数）
// ============================================================================
static const uint32_t kLunarInfo[201] = {
0x04bd8,0x04ae0,0x0a570,0x054d5,0x0d260,0x0d950,0x16554,0x056a0,0x09ad0,0x055d2,
0x04ae0,0x0a5b6,0x0a4d0,0x0d250,0x1d255,0x0b540,0x0d6a0,0x0ada2,0x095b0,0x14977,
0x04970,0x0a4b0,0x0b4b5,0x06a50,0x06d40,0x1ab54,0x02b60,0x09570,0x052f2,0x04970,
0x06566,0x0d4a0,0x0ea50,0x06e95,0x05ad0,0x02b60,0x186e3,0x092e0,0x1c8d7,0x0c950,
0x0d4a0,0x1d8a6,0x0b550,0x056a0,0x1a5b4,0x025d0,0x092d0,0x0d2b2,0x0a950,0x0b557,
0x06ca0,0x0b550,0x15355,0x04da0,0x0a5b0,0x14573,0x052b0,0x0a9a8,0x0e950,0x06aa0,
0x0aea6,0x0ab50,0x04b60,0x0aae4,0x0a570,0x05260,0x0f263,0x0d950,0x05b57,0x056a0,
0x096d0,0x04dd5,0x04ad0,0x0a4d0,0x0d4d4,0x0d250,0x0d558,0x0b540,0x0b6a0,0x195a6,
0x095b0,0x049b0,0x0a974,0x0a4b0,0x0b27a,0x06a50,0x06d40,0x0af46,0x0ab60,0x09570,
0x04af5,0x04970,0x064b0,0x074a3,0x0ea50,0x06b58,0x055c0,0x0ab60,0x096d5,0x092e0,
0x0c960,0x0d954,0x0d4a0,0x0da50,0x07552,0x056a0,0x0abb7,0x025d0,0x092d0,0x0cab5,
0x0a950,0x0b4a0,0x0baa4,0x0ad50,0x055d9,0x04ba0,0x0a5b0,0x15176,0x052b0,0x0a930,
0x07954,0x06aa0,0x0ad50,0x05b52,0x04b60,0x0a6e6,0x0a4e0,0x0d260,0x0ea65,0x0d530,
0x05aa0,0x076a3,0x096d0,0x04afb,0x04ad0,0x0a4d0,0x1d0b6,0x0d250,0x0d520,0x0dd45,
0x0b5a0,0x056d0,0x055b2,0x049b0,0x0a577,0x0a4b0,0x0aa50,0x1b255,0x06d20,0x0ada0,
0x14b63,0x09370,0x049f8,0x04970,0x064b0,0x168a6,0x0ea50,0x06b20,0x1a6c4,0x0aae0,
0x0a2e0,0x0d2e3,0x0c960,0x0d557,0x0d4a0,0x0da50,0x05d55,0x056a0,0x0a6d0,0x055d4,
0x052d0,0x0a9b8,0x0a950,0x0b4a0,0x0b6a6,0x0ad50,0x055a0,0x0aba4,0x0a5b0,0x052b0,
0x0b273,0x06930,0x07337,0x06aa0,0x0ad50,0x14b55,0x04b60,0x0a570,0x054e4,0x0d160,
0x0e968,0x0d520,0x0daa0,0x16aa6,0x056d0,0x04ae0,0x0a9d4,0x0a2d0,0x0d150,0x0f252,0x0d520
};

static int LunarLeapMonth(int y) { return kLunarInfo[y - 1900] & 0xf; }
static int LunarLeapDays(int y) {
    if (LunarLeapMonth(y) == 0) return 0;
    return (kLunarInfo[y - 1900] & 0x10000) ? 30 : 29;
}
static int LunarMonthDays(int y, int m) {
    return (kLunarInfo[y - 1900] & (0x10000 >> m)) ? 30 : 29;
}
static int LunarYearDays(int y) {
    int sum = 348;
    for (int i = 0x8000; i > 0x8; i >>= 1) {
        sum += (kLunarInfo[y - 1900] & i) ? 1 : 0;
    }
    return sum + LunarLeapDays(y);
}

// 公历 -> 农历：返回 年/月/日/是否闰月
struct LunarDate { int year, month, day; bool leap; };
static LunarDate SolarToLunar(int y, int m, int d) {
    // 以 1900-01-31（农历1900年正月初一）为基准
    struct tm base = {};
    base.tm_year = 1900 - 1900; base.tm_mon = 0; base.tm_mday = 31;
    base.tm_hour = 12; base.tm_min = 0; base.tm_sec = 0; base.tm_isdst = -1;
    time_t base_ts = mktime(&base);

    struct tm cur = {};
    cur.tm_year = y - 1900; cur.tm_mon = m - 1; cur.tm_mday = d;
    cur.tm_hour = 12; cur.tm_min = 0; cur.tm_sec = 0; cur.tm_isdst = -1;
    time_t cur_ts = mktime(&cur);

    int offset = (int)((cur_ts - base_ts) / 86400);
    int temp = 0, i = 1900;
    while (i < 2101 && offset > 0) {
        temp = LunarYearDays(i);
        offset -= temp;
        i++;
    }
    if (offset < 0) { offset += temp; i--; }

    int ly = i;
    int leap = LunarLeapMonth(ly);
    bool isLeap = false;
    int mm = 1;
    while (mm <= 12 && offset > 0) {
        if (leap > 0 && mm == leap + 1 && !isLeap) {
            mm--;
            isLeap = true;
            temp = LunarLeapDays(ly);
        } else {
            temp = LunarMonthDays(ly, mm);
        }
        if (isLeap && mm == leap + 1) isLeap = false;
        offset -= temp;
        mm++;
    }
    if (offset == 0 && leap > 0 && mm == leap + 1) {
        if (isLeap) isLeap = false;
        else { isLeap = true; mm--; }
    }
    if (offset < 0) { offset += temp; mm--; }
    return { ly, mm, offset + 1, isLeap };
}

static const char* kGan[10] = { "甲","乙","丙","丁","戊","己","庚","辛","壬","癸" };
static const char* kZhi[12] = { "子","丑","寅","卯","辰","巳","午","未","申","酉","戌","亥" };
static const char* kLunarMonth[12] = {
    "正","二","三","四","五","六","七","八","九","十","十一","十二"
};
static const char* kLunarDay[30] = {
    "初一","初二","初三","初四","初五","初六","初七","初八","初九","初十",
    "十一","十二","十三","十四","十五","十六","十七","十八","十九","二十",
    "廿一","廿二","廿三","廿四","廿五","廿六","廿七","廿八","廿九","三十"
};
static const char* kWeek[7] = { "周一","周二","周三","周四","周五","周六","周日" };

// ============================================================================
// 自定义显示类：待机时全屏时钟（日期/时间/农历），聊天时自动让位给多行字幕
// 复用官方 SpiLcdDisplay 的 LVGL 主题、多行字幕、表情等全部能力
// ============================================================================
// 字体：不显式设置，继承官方主题字体（含中文 fallback 动态字形缓存）
// 若指定裸 BUILTIN_TEXT_FONT（纯 ASCII），中文会全部显示为空白

// 构图 E：所有文本对象统一 LV_ALIGN_CENTER, 0, y，水平方向不可能跑偏。
// 时间放大只对「单个」label 做中心轴心缩放：
// LVGL 9 的 transform pivot 默认左上角，直接缩放会按字宽右下溢；
// 先把轴心设成文字中心 lv_pct(50)，放大后视觉中心保持不变。
// 单 label + 中心轴心 = 小时/分钟不可能各自跑偏（双 label 才会）。
static void SetScaleFromCenter(lv_obj_t* obj, uint16_t scale) {
    lv_obj_set_style_transform_pivot_x(obj, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(obj, lv_pct(50), 0);
    lv_obj_set_style_transform_scale(obj, scale, 0);
}

class ClockLcdDisplay : public SpiLcdDisplay {
public:
    ClockLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                    int width, int height, int offset_x, int offset_y,
                    bool mirror_x, bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y,
                        mirror_x, mirror_y, swap_xy) {}

    void SetupUI() override {
        SpiLcdDisplay::SetupUI();   // 先建好官方 UI（含多行字幕）

        DisplayLockGuard lock(this);
        auto screen = lv_screen_active();

        // 全屏时钟层：黑底，盖住官方 UI；聊天时隐藏
        clock_root_ = lv_obj_create(screen);
        lv_obj_set_size(clock_root_, LV_HOR_RES, LV_VER_RES);
        lv_obj_set_style_radius(clock_root_, 0, 0);
        lv_obj_set_style_pad_all(clock_root_, 0, 0);
        lv_obj_set_style_border_width(clock_root_, 0, 0);
        lv_obj_set_style_bg_color(clock_root_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(clock_root_, LV_OPA_COVER, 0);
        lv_obj_align(clock_root_, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_clear_flag(clock_root_, LV_OBJ_FLAG_SCROLLABLE);

        // 顶部：固定宽度容器放天气图标 + 城市天气温度
        // 明确给 220x28，不用 LV_SIZE_CONTENT，避免循环依赖导致宽度塌陷
        city_weather_box_ = lv_obj_create(clock_root_);
        lv_obj_set_size(city_weather_box_, 220, 28);
        lv_obj_set_style_pad_all(city_weather_box_, 0, 0);
        lv_obj_set_style_border_width(city_weather_box_, 0, 0);
        lv_obj_set_style_bg_opa(city_weather_box_, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(city_weather_box_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(city_weather_box_, LV_ALIGN_CENTER, 0, -88);

        // 图标用 LVGL 基本对象拼出，不依赖字体字形（☀ 等符号在 cbin 字库无字形会丢失）
        weather_icon_ = lv_obj_create(city_weather_box_);
        lv_obj_set_size(weather_icon_, 24, 24);
        lv_obj_set_style_pad_all(weather_icon_, 0, 0);
        lv_obj_set_style_border_width(weather_icon_, 0, 0);
        lv_obj_set_style_bg_opa(weather_icon_, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(weather_icon_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(weather_icon_, LV_ALIGN_LEFT_MID, 8, 0);

        // 太阳：核心圆 + 4 条射线
        icon_sun_[0] = IconPart(weather_icon_, 10, 10, 5, 0xFFD54A, 0, -2);
        icon_sun_[1] = IconPart(weather_icon_, 2, 4, 1, 0xFFD54A, 0, -9);
        icon_sun_[2] = IconPart(weather_icon_, 2, 4, 1, 0xFFD54A, 0, 5);
        icon_sun_[3] = IconPart(weather_icon_, 4, 2, 1, 0xFFD54A, -9, -2);
        icon_sun_[4] = IconPart(weather_icon_, 4, 2, 1, 0xFFD54A, 9, -2);
        // 云：3 个圆叠加
        icon_cloud_[0] = IconPart(weather_icon_, 13, 8, 4, 0xE8F4F8, 0, 2);
        icon_cloud_[1] = IconPart(weather_icon_, 8, 8, 4, 0xE8F4F8, -5, -1);
        icon_cloud_[2] = IconPart(weather_icon_, 8, 8, 4, 0xE8F4F8, 5, -2);
        // 降水：3 个点/条（颜色大小由 UpdateWeatherIcon 按天气切换）
        icon_precip_[0] = IconPart(weather_icon_, 2, 4, 1, 0x7FD8FF, -6, 9);
        icon_precip_[1] = IconPart(weather_icon_, 2, 4, 1, 0x7FD8FF, 0, 9);
        icon_precip_[2] = IconPart(weather_icon_, 2, 4, 1, 0x7FD8FF, 6, 9);
        // 雾：3 条横线
        icon_fog_[0] = IconPart(weather_icon_, 14, 2, 1, 0xB0C0C8, 0, -5);
        icon_fog_[1] = IconPart(weather_icon_, 14, 2, 1, 0xB0C0C8, 0, 0);
        icon_fog_[2] = IconPart(weather_icon_, 14, 2, 1, 0xB0C0C8, 0, 5);
        UpdateWeatherIcon(0);

        city_weather_label_ = lv_label_create(city_weather_box_);
        lv_obj_set_style_text_color(city_weather_label_, lv_color_hex(0x7FD8DE), 0);
        lv_label_set_text(city_weather_label_, "北京 · 晴 12°C");
        lv_obj_align(city_weather_label_, LV_ALIGN_LEFT_MID, 32, 0);
        // 天气行默认就显示（太阳符号 + 占位文字），保证符号一定可见；
        // 后台拿到真实天气后由 UpdateStatusBar 更新内容。

        // 中间：霓虹描边卡片放时间，30px 字库 + 中心轴心放大到 2 倍
        time_card_ = lv_obj_create(clock_root_);
        lv_obj_set_size(time_card_, 190, 70);
        lv_obj_set_style_radius(time_card_, 12, 0);
        lv_obj_set_style_pad_all(time_card_, 0, 0);
        lv_obj_set_style_bg_color(time_card_, lv_color_hex(0x0C1620), 0);
        lv_obj_set_style_bg_opa(time_card_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(time_card_, lv_color_hex(0x185FA5), 0);
        lv_obj_set_style_border_width(time_card_, 1, 0);
        lv_obj_clear_flag(time_card_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(time_card_, LV_ALIGN_CENTER, 0, -18);

        // 小时青色、分钟金色：单 label 内联染色，整体居中
        time_label_ = lv_label_create(time_card_);
        lv_label_set_recolor(time_label_, true);
        lv_obj_set_style_text_font(time_label_, &font_noto_sans_basic_30_4, 0);
        lv_obj_set_style_text_align(time_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(time_label_, "#7FD8DE 20:##D4A85A 30#");
        lv_obj_align(time_label_, LV_ALIGN_CENTER, 0, 0);
        SetScaleFromCenter(time_label_, 512);  // 2.0x，以文字中心为轴，居中不变

        // 日期 + 秒：一个 label，秒每秒刷新
        // 开启内联染色，只把秒的数字染红，"秒"字保持白色
        date_label_ = lv_label_create(clock_root_);
        lv_label_set_recolor(date_label_, true);
        lv_obj_set_style_text_color(date_label_, lv_color_white(), 0);
        lv_obj_set_style_text_align(date_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(date_label_, "11/27 周五 #FF4D4F 00#秒");
        lv_obj_align(date_label_, LV_ALIGN_CENTER, 0, 40);

        // 农历
        lunar_label_ = lv_label_create(clock_root_);
        lv_obj_set_style_text_color(lunar_label_, lv_color_hex(0xA8B8C0), 0);
        lv_obj_set_style_text_align(lunar_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(lunar_label_, "农历丙午年十月十九");
        lv_obj_align(lunar_label_, LV_ALIGN_CENTER, 0, 76);

        // 后台任务只启动一次（SetupUI 可能被调用多次）
        static bool weather_task_started = false;
        if (!weather_task_started) {
            weather_task_started = true;
            xTaskCreate(WeatherTask, "weather", 4096, nullptr, 1, nullptr);
        }

        lv_obj_add_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);  // 由 UpdateStatusBar 控制
        ESP_LOGI(TAG, "ClockLcdDisplay SetupUI done");
    }

    void UpdateStatusBar(bool update_all = false) override {
        LvglDisplay::UpdateStatusBar(update_all);   // 保留官方音量/电量/状态图标刷新

        DeviceState state = Application::GetInstance().GetDeviceState();
        // kDeviceStateIdle=3（见 device_state.h）；仅待机显示全屏时钟
        bool idle = (state == kDeviceStateIdle);

        DisplayLockGuard lock(this);
        if (clock_root_ == nullptr) return;

        if (!idle) {
            if (!lv_obj_has_flag(clock_root_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
            }
            last_clock_min_ = -1;   // 回到待机时强制刷新全部
            return;
        }

        time_t now = time(NULL);
        struct tm* tm = localtime(&now);
        if (tm == nullptr || tm->tm_year < (2025 - 1900)) return;  // 未校时不显示

        // 日期 + 秒：一个 label，秒每秒刷新（tm_wday: 0=周日）
        char date_text[48];
        snprintf(date_text, sizeof(date_text), "%02d/%02d %s #FF4D4F %02d#秒",
                 tm->tm_mon + 1, tm->tm_mday,
                 kWeek[(tm->tm_wday + 6) % 7], tm->tm_sec);
        lv_label_set_text(date_label_, date_text);

        int cur_min = tm->tm_hour * 60 + tm->tm_min;
        if (!update_all && cur_min == last_clock_min_) {
            if (lv_obj_has_flag(clock_root_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_clear_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
            }
            return;  // 秒已刷新，其余按分钟更新
        }
        last_clock_min_ = cur_min;

        // 时间：小时青色、分钟金色，单 label 内联染色，整体居中
        char time_text[32];
        snprintf(time_text, sizeof(time_text), "#7FD8DE %02d:##D4A85A %02d#",
                 tm->tm_hour, tm->tm_min);
        lv_label_set_text(time_label_, time_text);

        // 农历
        LunarDate ld = SolarToLunar(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday);
        char lunar[48];
        snprintf(lunar, sizeof(lunar), "农历%s%s年%s%s月%s",
                 kGan[(ld.year - 4) % 10], kZhi[(ld.year - 4) % 12],
                 ld.leap ? "闰" : "", kLunarMonth[ld.month - 1], kLunarDay[ld.day - 1]);
        lv_label_set_text(lunar_label_, lunar);

        // 天气：城市 · 天气 温度（按分钟刷新，缓存由后台任务更新）
        if (g_weather_ready.load()) {
            int code = g_weather_code.load();
            char city[16];
            CopyCityDisplay(g_city, city, sizeof(city), 4);
            char wx[64];
            snprintf(wx, sizeof(wx), "%s · %s %.0f°C",
                     city, WeatherText(code), g_weather_temp.load());
            lv_label_set_text(city_weather_label_, wx);
            UpdateWeatherIcon(code);   // 按天气切换图标（太阳/云/雨/雪/雾）
            if (lv_obj_has_flag(city_weather_box_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_clear_flag(city_weather_box_, LV_OBJ_FLAG_HIDDEN);
            }
        }

        if (lv_obj_has_flag(clock_root_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_clear_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
        }
    }

private:
    lv_obj_t* clock_root_ = nullptr;
    lv_obj_t* city_weather_box_ = nullptr;  // 顶部固定宽度天气容器
    lv_obj_t* city_weather_label_ = nullptr;
    lv_obj_t* time_card_ = nullptr;         // 霓虹描边卡片
    lv_obj_t* time_label_ = nullptr;        // 单 label 内联染色
    lv_obj_t* date_label_ = nullptr;        // 日期 + 秒
    lv_obj_t* lunar_label_ = nullptr;
    lv_obj_t* weather_icon_ = nullptr;      // 天气图标容器
    lv_obj_t* icon_sun_[5] = {nullptr};     // 太阳核心+4射线
    lv_obj_t* icon_cloud_[3] = {nullptr};   // 云朵3圆
    lv_obj_t* icon_precip_[3] = {nullptr};  // 降水3点
    lv_obj_t* icon_fog_[3] = {nullptr};     // 雾3横线
    int last_clock_min_ = -1;

    static void ShowPart(lv_obj_t* o, bool show) {
        if (o == nullptr) return;
        if (show) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }

    // 按天气 code 切换图标各部件显示
    void UpdateWeatherIcon(int code) {
        bool sun = (code == 0 || code == 1);
        bool cloud = (code >= 1 && code <= 3) || (code == 45 || code == 48) ||
                     (code >= 51 && code <= 67) || (code >= 71 && code <= 77) ||
                     (code >= 80 && code <= 86) || (code >= 95);
        bool precip = (code >= 51 && code <= 67) || (code >= 71 && code <= 77) ||
                      (code >= 80 && code <= 86) || (code >= 95);
        bool snow = (code >= 71 && code <= 77) || (code >= 85 && code <= 86);
        bool thunder = (code >= 95);
        bool fog = (code == 45 || code == 48);

        for (int i = 0; i < 5; ++i) ShowPart(icon_sun_[i], sun);
        for (int i = 0; i < 3; ++i) ShowPart(icon_cloud_[i], cloud);
        // 降水：雪=白色圆点、雷雨=黄色、其余=蓝色雨丝
        uint32_t precip_color = thunder ? 0xFFD54A : (snow ? 0xFFFFFF : 0x7FD8FF);
        int precip_w = snow ? 3 : 2;
        int precip_h = snow ? 3 : 4;
        for (int i = 0; i < 3; ++i) {
            if (icon_precip_[i] != nullptr) {
                lv_obj_set_style_bg_color(icon_precip_[i], lv_color_hex(precip_color), 0);
                lv_obj_set_size(icon_precip_[i], precip_w, precip_h);
            }
            ShowPart(icon_precip_[i], precip);
        }
        for (int i = 0; i < 3; ++i) ShowPart(icon_fog_[i], fog);
    }
};

class XINGZHI_CUBE_1_54TFT_WIFI : public WifiBoard {
private:
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    SpiLcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;
    PowerManager* power_manager_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    void InitializePowerManager() {
        power_manager_ = new PowerManager(GPIO_NUM_38);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            if (is_charging) {
                power_save_timer_->SetEnabled(false);
            } else {
                power_save_timer_->SetEnabled(true);
            }
        });
    }

    void InitializePowerSaveTimer() {
        rtc_gpio_init(GPIO_NUM_21);
        rtc_gpio_set_direction(GPIO_NUM_21, RTC_GPIO_MODE_OUTPUT_ONLY);
        rtc_gpio_set_level(GPIO_NUM_21, 1);

        power_save_timer_ = new PowerSaveTimer(-1, 60, 300);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "Shutting down");
            rtc_gpio_set_level(GPIO_NUM_21, 0);
            // 启用保持功能，确保睡眠期间电平不变
            rtc_gpio_hold_en(GPIO_NUM_21);
            esp_lcd_panel_disp_on_off(panel_, false); //关闭显示
            esp_deep_sleep_start();
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SDA;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SCL;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        volume_up_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    void InitializeSt7789Display() {
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS;
        io_config.dc_gpio_num = DISPLAY_DC;
        io_config.spi_mode = 3;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io_));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RES;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));

        // 仅这一行改动：用带时钟界面的 ClockLcdDisplay 替代 SpiLcdDisplay
        display_ = new ClockLcdDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

public:
    XINGZHI_CUBE_1_54TFT_WIFI() :
        boot_button_(BOOT_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeButtons();
        InitializeSt7789Display();
        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = power_manager_->IsCharging();
        discharging = power_manager_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = power_manager_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(XINGZHI_CUBE_1_54TFT_WIFI);
