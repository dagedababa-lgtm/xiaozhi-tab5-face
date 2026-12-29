#pragma GCC optimize("O3")

#include "tab5_face_display.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_psram.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <src/misc/cache/lv_cache.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "tab5_audio_codec.h"

#define TAG "Tab5FaceDisplay"

namespace {

constexpr uint32_t kBgHex = 0x070B14;
constexpr uint16_t kBgRgb565 =
    static_cast<uint16_t>(((0x07 & 0xF8) << 8) | ((0x0B & 0xFC) << 3) | (0x14 >> 3));

constexpr int kLeftEyeCenterX = 430;
constexpr int kRightEyeCenterX = 850;
constexpr int kEyesCenterY = 266;

constexpr int kSocketW = 246;
constexpr int kSocketH = 258;
constexpr int kIrisBaseW = 212;
constexpr int kIrisBaseH = 224;
constexpr int kPupilBaseW = 102;
constexpr int kPupilBaseH = 110;

static inline uint16_t Rgb888To565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t BlendRgb565(uint8_t bg_r, uint8_t bg_g, uint8_t bg_b, uint8_t fg_r,
                                   uint8_t fg_g, uint8_t fg_b, int alpha256) {
    alpha256 = std::clamp(alpha256, 0, 256);
    uint8_t r = static_cast<uint8_t>((bg_r * (256 - alpha256) + fg_r * alpha256) >> 8);
    uint8_t g = static_cast<uint8_t>((bg_g * (256 - alpha256) + fg_g * alpha256) >> 8);
    uint8_t b = static_cast<uint8_t>((bg_b * (256 - alpha256) + fg_b * alpha256) >> 8);
    return Rgb888To565(r, g, b);
}

static inline float LerpF(float a, float b, float t) { return a + (b - a) * t; }

}  // namespace

Tab5FaceDisplay::Tab5FaceDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                                 Tab5FaceTracker* tracker)
    : LcdDisplay(panel_io, panel, kScreenW, kScreenH), tracker_(tracker) {
    ESP_LOGI(TAG, "Initialize LVGL library for Tab5 1280x720 landscape face UI");
    lv_init();

#if CONFIG_SPIRAM && CONFIG_LV_USE_BUILTIN_MALLOC
    // Expand LVGL heap in PSRAM so large 1280x720 fonts/images never starve LV_MEM_SIZE.
    const size_t extra_total = 2048 * 1024;
    const size_t chunk_size = LV_MEM_SIZE;
    size_t added = 0;
    while (added < extra_total) {
        size_t this_chunk = std::min(chunk_size, extra_total - added);
        void* pool = heap_caps_malloc(this_chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pool == nullptr || lv_mem_add_pool(pool, this_chunk) == nullptr) {
            if (pool != nullptr) {
                heap_caps_free(pool);
            }
            break;
        }
        added += this_chunk;
    }
#endif

    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 2;
    port_cfg.timer_period_ms = 16;
    port_cfg.task_stack = 12288;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;  // Core 1 runs UI; Core 0 runs ESPDet-Pico AI
#endif
    lvgl_port_init(&port_cfg);

    // Allocate double-buffered draw strips in DMA-capable 200MHz PSRAM so internal SRAM stays free
    // for ESP-SR AFE, Wi-Fi SDIO, and audio DMA!
    lvgl_port_display_cfg_t disp_cfg = {};
    disp_cfg.io_handle = panel_io;
    disp_cfg.panel_handle = panel;
    disp_cfg.control_handle = nullptr;
    disp_cfg.buffer_size = static_cast<uint32_t>(kScreenW * 96);
    disp_cfg.double_buffer = true;
    disp_cfg.hres = kNativePanelW;
    disp_cfg.vres = kNativePanelH;
    disp_cfg.monochrome = false;
    disp_cfg.color_format = LV_COLOR_FORMAT_RGB565;
    disp_cfg.flags.buff_dma = true;
    disp_cfg.flags.buff_spiram = true;
    disp_cfg.flags.sw_rotate = true;  // Hardware PPA SRM rotation on ESP32-P4

    lvgl_port_display_dsi_cfg_t dsi_cfg = {};
    dsi_cfg.flags.avoid_tearing = false;

    display_ = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add Tab5 DSI display");
        return;
    }

    // LV_DISPLAY_ROTATION_90 maps logical (1280x720) -> native (720x1280) via PPA_SRM_ROTATION_ANGLE_90:
    // nx = ly, ny = 1279 - lx (front camera at top bezel, upright landscape!)
    if (Lock(0)) {
        lv_display_set_rotation(display_, LV_DISPLAY_ROTATION_90);
        Unlock();
    }

    // Force dark sci-fi theme as default on Tab5 face display
    auto dark = LvglThemeManager::GetInstance().GetTheme("dark");
    if (dark != nullptr) {
        current_theme_ = dark;
    }
}

Tab5FaceDisplay::~Tab5FaceDisplay() {
    if (anim_timer_ != nullptr) {
        lv_timer_delete(anim_timer_);
        anim_timer_ = nullptr;
    }
    if (mouth_buf_ != nullptr) {
        heap_caps_free(mouth_buf_);
        mouth_buf_ = nullptr;
    }
    if (pip_buf_ != nullptr) {
        heap_caps_free(pip_buf_);
        pip_buf_ = nullptr;
    }
}

void Tab5FaceDisplay::CreateEye(lv_obj_t* parent, EyeWidgets& eye, int center_x, int center_y) {
    // 1. Soft outer ambient halo
    eye.aura = lv_obj_create(parent);
    lv_obj_remove_style_all(eye.aura);
    lv_obj_set_size(eye.aura, kSocketW + 36, kSocketH + 36);
    lv_obj_set_pos(eye.aura, center_x - (kSocketW + 36) / 2, center_y - (kSocketH + 36) / 2);
    lv_obj_set_style_radius(eye.aura, 114, 0);
    lv_obj_set_style_bg_color(eye.aura, lv_color_hex(0x00E5FF), 0);
    lv_obj_set_style_bg_opa(eye.aura, LV_OPA_10, 0);
    lv_obj_remove_flag(eye.aura, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 2. Eye socket container (clips eyelids & moving iris cleanly)
    eye.socket = lv_obj_create(parent);
    lv_obj_remove_style_all(eye.socket);
    lv_obj_set_size(eye.socket, kSocketW, kSocketH);
    lv_obj_set_pos(eye.socket, center_x - kSocketW / 2, center_y - kSocketH / 2);
    lv_obj_set_style_radius(eye.socket, 96, 0);
    lv_obj_set_style_bg_color(eye.socket, lv_color_hex(0x0B1322), 0);
    lv_obj_set_style_bg_opa(eye.socket, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(eye.socket, 2, 0);
    lv_obj_set_style_border_color(eye.socket, lv_color_hex(0x182B49), 0);
    lv_obj_set_style_clip_corner(eye.socket, true, 0);
    lv_obj_remove_flag(eye.socket, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 3. Luminous Iris (translates with face gaze!)
    eye.iris = lv_obj_create(eye.socket);
    lv_obj_remove_style_all(eye.iris);
    lv_obj_set_size(eye.iris, kIrisBaseW, kIrisBaseH);
    lv_obj_align(eye.iris, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(eye.iris, 88, 0);
    lv_obj_set_style_bg_color(eye.iris, lv_color_hex(0x00E5FF), 0);
    lv_obj_set_style_bg_grad_color(eye.iris, lv_color_hex(0x0088CC), 0);
    lv_obj_set_style_bg_grad_dir(eye.iris, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(eye.iris, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye.iris, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 4. Deep Pupil core (moves with extra parallax inside iris for 3D depth)
    eye.pupil = lv_obj_create(eye.iris);
    lv_obj_remove_style_all(eye.pupil);
    lv_obj_set_size(eye.pupil, kPupilBaseW, kPupilBaseH);
    lv_obj_align(eye.pupil, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(eye.pupil, 48, 0);
    lv_obj_set_style_bg_color(eye.pupil, lv_color_hex(0x061A2E), 0);
    lv_obj_set_style_bg_opa(eye.pupil, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye.pupil, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 5. Twin specular catchlights (give the eyes life & sparkle)
    eye.spec_main = lv_obj_create(eye.iris);
    lv_obj_remove_style_all(eye.spec_main);
    lv_obj_set_size(eye.spec_main, 36, 36);
    lv_obj_align(eye.spec_main, LV_ALIGN_CENTER, -38, -42);
    lv_obj_set_style_radius(eye.spec_main, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(eye.spec_main, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(eye.spec_main, LV_OPA_90, 0);
    lv_obj_remove_flag(eye.spec_main, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    eye.spec_sub = lv_obj_create(eye.iris);
    lv_obj_remove_style_all(eye.spec_sub);
    lv_obj_set_size(eye.spec_sub, 16, 16);
    lv_obj_align(eye.spec_sub, LV_ALIGN_CENTER, 36, 40);
    lv_obj_set_style_radius(eye.spec_sub, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(eye.spec_sub, lv_color_hex(0xE0F7FF), 0);
    lv_obj_set_style_bg_opa(eye.spec_sub, LV_OPA_80, 0);
    lv_obj_remove_flag(eye.spec_sub, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 6. Upper eyelid mask (slides down for blinks, sleepy, cool, squinting)
    eye.upper_lid = lv_obj_create(eye.socket);
    lv_obj_remove_style_all(eye.upper_lid);
    lv_obj_set_size(eye.upper_lid, kSocketW + 16, kSocketH + 12);
    lv_obj_set_pos(eye.upper_lid, -8, -(kSocketH + 12));
    lv_obj_set_style_radius(eye.upper_lid, 36, 0);
    lv_obj_set_style_bg_color(eye.upper_lid, lv_color_hex(kBgHex), 0);
    lv_obj_set_style_bg_opa(eye.upper_lid, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye.upper_lid, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 7. Lower eyelid mask (rises with rounded top for happy ^_^ crescent eyes!)
    eye.lower_lid = lv_obj_create(eye.socket);
    lv_obj_remove_style_all(eye.lower_lid);
    lv_obj_set_size(eye.lower_lid, kSocketW + 30, kSocketH + 20);
    lv_obj_set_pos(eye.lower_lid, -15, kSocketH);
    lv_obj_set_style_radius(eye.lower_lid, 118, 0);
    lv_obj_set_style_bg_color(eye.lower_lid, lv_color_hex(kBgHex), 0);
    lv_obj_set_style_bg_opa(eye.lower_lid, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye.lower_lid, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // 8. Angled expressive brow mask above eye (rotates for angry \ / and sad / \ eyebrows)
    eye.brow = lv_obj_create(parent);
    lv_obj_remove_style_all(eye.brow);
    lv_obj_set_size(eye.brow, kSocketW + 56, 94);
    lv_obj_set_pos(eye.brow, center_x - (kSocketW + 56) / 2, center_y - kSocketH / 2 - 52);
    lv_obj_set_style_radius(eye.brow, 18, 0);
    lv_obj_set_style_bg_color(eye.brow, lv_color_hex(kBgHex), 0);
    lv_obj_set_style_bg_opa(eye.brow, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(eye.brow, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(eye.brow, 5, 0);
    lv_obj_set_style_border_color(eye.brow, lv_color_hex(0x00E5FF), 0);
    lv_obj_set_style_transform_pivot_x(eye.brow, (kSocketW + 56) / 2, 0);
    lv_obj_set_style_transform_pivot_y(eye.brow, 47, 0);
    lv_obj_add_flag(eye.brow, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(eye.brow, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
}

void Tab5FaceDisplay::SetupUI() {
    if (setup_ui_called_) {
        return;
    }
    Display::SetupUI();
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();

    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(kBgHex), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(0xEAF4FF), 0);
    lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);

    // Full-screen interactive face stage (tap anywhere to wake / toggle Xiaozhi chat!)
    container_ = lv_obj_create(screen);
    lv_obj_remove_style_all(container_);
    lv_obj_set_size(container_, kScreenW, kScreenH);
    lv_obj_set_style_bg_color(container_, lv_color_hex(kBgHex), 0);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(container_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(container_, OnFaceTapCb, LV_EVENT_CLICKED, this);

    // Subtle ambient state glow behind the eyes & mouth
    ambient_glow_ = lv_obj_create(container_);
    lv_obj_remove_style_all(ambient_glow_);
    lv_obj_set_size(ambient_glow_, 820, 420);
    lv_obj_align(ambient_glow_, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_radius(ambient_glow_, 210, 0);
    lv_obj_set_style_bg_color(ambient_glow_, lv_color_hex(0x00E5FF), 0);
    lv_obj_set_style_bg_opa(ambient_glow_, 12, 0);
    lv_obj_remove_flag(ambient_glow_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    face_stage_ = lv_obj_create(container_);
    lv_obj_remove_style_all(face_stage_);
    lv_obj_set_size(face_stage_, kScreenW, kScreenH);
    lv_obj_remove_flag(face_stage_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // Rosy blush cheeks (below outer corners of both eyes)
    left_cheek_ = lv_obj_create(face_stage_);
    lv_obj_remove_style_all(left_cheek_);
    lv_obj_set_size(left_cheek_, 104, 46);
    lv_obj_set_pos(left_cheek_, kLeftEyeCenterX - 165, kEyesCenterY + 122);
    lv_obj_set_style_radius(left_cheek_, 23, 0);
    lv_obj_set_style_bg_color(left_cheek_, lv_color_hex(0xFF5C8D), 0);
    lv_obj_set_style_bg_opa(left_cheek_, 0, 0);
    lv_obj_remove_flag(left_cheek_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    right_cheek_ = lv_obj_create(face_stage_);
    lv_obj_remove_style_all(right_cheek_);
    lv_obj_set_size(right_cheek_, 104, 46);
    lv_obj_set_pos(right_cheek_, kRightEyeCenterX + 61, kEyesCenterY + 122);
    lv_obj_set_style_radius(right_cheek_, 23, 0);
    lv_obj_set_style_bg_color(right_cheek_, lv_color_hex(0xFF5C8D), 0);
    lv_obj_set_style_bg_opa(right_cheek_, 0, 0);
    lv_obj_remove_flag(right_cheek_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // Create both big expressive eyes
    CreateEye(face_stage_, left_eye_, kLeftEyeCenterX, kEyesCenterY);
    CreateEye(face_stage_, right_eye_, kRightEyeCenterX, kEyesCenterY);

    // Animated teardrops for sad / crying emotions
    left_tear_ = lv_obj_create(face_stage_);
    lv_obj_remove_style_all(left_tear_);
    lv_obj_set_size(left_tear_, 24, 38);
    lv_obj_set_pos(left_tear_, kLeftEyeCenterX - 115, kEyesCenterY + 115);
    lv_obj_set_style_radius(left_tear_, 12, 0);
    lv_obj_set_style_bg_color(left_tear_, lv_color_hex(0x52B7FF), 0);
    lv_obj_set_style_bg_opa(left_tear_, LV_OPA_80, 0);
    lv_obj_add_flag(left_tear_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(left_tear_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    right_tear_ = lv_obj_create(face_stage_);
    lv_obj_remove_style_all(right_tear_);
    lv_obj_set_size(right_tear_, 24, 38);
    lv_obj_set_pos(right_tear_, kRightEyeCenterX + 91, kEyesCenterY + 115);
    lv_obj_set_style_radius(right_tear_, 12, 0);
    lv_obj_set_style_bg_color(right_tear_, lv_color_hex(0x52B7FF), 0);
    lv_obj_set_style_bg_opa(right_tear_, LV_OPA_80, 0);
    lv_obj_add_flag(right_tear_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(right_tear_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    // Floating emotion accent symbol (e.g. "Zzz", "?", "!")
    emotion_badge_ = lv_label_create(face_stage_);
    lv_label_set_text(emotion_badge_, "");
    lv_obj_set_style_text_font(emotion_badge_, text_font, 0);
    lv_obj_set_style_text_color(emotion_badge_, lv_color_hex(0xFFD166), 0);
    lv_obj_set_pos(emotion_badge_, kRightEyeCenterX + 142, kEyesCenterY - 148);

    // Procedural anti-aliased Mouth image buffer (300 x 116 RGB565 in PSRAM)
    const size_t mouth_bytes = kMouthW * kMouthH * sizeof(uint16_t);
    mouth_buf_ = static_cast<uint16_t*>(
        heap_caps_aligned_calloc(64, mouth_bytes, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (mouth_buf_ != nullptr) {
        std::fill_n(mouth_buf_, kMouthW * kMouthH, kBgRgb565);
        mouth_dsc_ = {};
        mouth_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        mouth_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        mouth_dsc_.header.w = kMouthW;
        mouth_dsc_.header.h = kMouthH;
        mouth_dsc_.header.stride = kMouthW * sizeof(uint16_t);
        mouth_dsc_.data_size = mouth_bytes;
        mouth_dsc_.data = reinterpret_cast<const uint8_t*>(mouth_buf_);

        mouth_img_ = lv_image_create(face_stage_);
        lv_image_set_src(mouth_img_, &mouth_dsc_);
        lv_obj_set_pos(mouth_img_, (kScreenW - kMouthW) / 2, 466);
        lv_obj_remove_flag(mouth_img_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    }

    // Top Status Bar (1280 x 54, translucent dark glass)
    top_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(top_bar_);
    lv_obj_set_size(top_bar_, kScreenW, 54);
    lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(top_bar_, lv_color_hex(0x0A101D), 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_60, 0);
    lv_obj_set_style_pad_left(top_bar_, 22, 0);
    lv_obj_set_style_pad_right(top_bar_, 22, 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(top_bar_, LV_OBJ_FLAG_SCROLLABLE);

    // Top-left cluster: Wi-Fi icon + Face-Lock indicator pill
    lv_obj_t* left_cluster = lv_obj_create(top_bar_);
    lv_obj_remove_style_all(left_cluster);
    lv_obj_set_size(left_cluster, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(left_cluster, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left_cluster, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left_cluster, 14, 0);

    network_label_ = lv_label_create(left_cluster);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lv_color_hex(0xD6E8FF), 0);

    face_lock_pill_ = lv_obj_create(left_cluster);
    lv_obj_remove_style_all(face_lock_pill_);
    lv_obj_set_size(face_lock_pill_, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_radius(face_lock_pill_, 18, 0);
    lv_obj_set_style_bg_color(face_lock_pill_, lv_color_hex(0x132036), 0);
    lv_obj_set_style_bg_opa(face_lock_pill_, LV_OPA_80, 0);
    lv_obj_set_style_border_width(face_lock_pill_, 1, 0);
    lv_obj_set_style_border_color(face_lock_pill_, lv_color_hex(0x28436B), 0);
    lv_obj_set_style_pad_left(face_lock_pill_, 12, 0);
    lv_obj_set_style_pad_right(face_lock_pill_, 14, 0);
    lv_obj_set_style_pad_column(face_lock_pill_, 8, 0);
    lv_obj_set_flex_flow(face_lock_pill_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(face_lock_pill_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    face_lock_dot_ = lv_obj_create(face_lock_pill_);
    lv_obj_remove_style_all(face_lock_dot_);
    lv_obj_set_size(face_lock_dot_, 10, 10);
    lv_obj_set_style_radius(face_lock_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(face_lock_dot_, lv_color_hex(0x6C84A6), 0);
    lv_obj_set_style_bg_opa(face_lock_dot_, LV_OPA_COVER, 0);

    face_lock_label_ = lv_label_create(face_lock_pill_);
    lv_label_set_text(face_lock_label_, "巡航中");
    lv_obj_set_style_text_font(face_lock_label_, text_font, 0);
    lv_obj_set_style_text_color(face_lock_label_, lv_color_hex(0x9AB4D8), 0);

    // Top-right cluster: CAM preview toggle pill + Mute + Battery
    lv_obj_t* right_cluster = lv_obj_create(top_bar_);
    lv_obj_remove_style_all(right_cluster);
    lv_obj_set_size(right_cluster, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(right_cluster, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_cluster, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right_cluster, 14, 0);

    cam_btn_ = lv_obj_create(right_cluster);
    lv_obj_remove_style_all(cam_btn_);
    lv_obj_set_size(cam_btn_, LV_SIZE_CONTENT, 38);
    lv_obj_set_style_radius(cam_btn_, 19, 0);
    lv_obj_set_style_bg_color(cam_btn_, lv_color_hex(0x162640), 0);
    lv_obj_set_style_bg_opa(cam_btn_, LV_OPA_90, 0);
    lv_obj_set_style_border_width(cam_btn_, 1, 0);
    lv_obj_set_style_border_color(cam_btn_, lv_color_hex(0x2E5388), 0);
    lv_obj_set_style_pad_left(cam_btn_, 16, 0);
    lv_obj_set_style_pad_right(cam_btn_, 16, 0);
    lv_obj_set_flex_flow(cam_btn_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cam_btn_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(cam_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cam_btn_, OnCamToggleCb, LV_EVENT_CLICKED, this);

    cam_btn_label_ = lv_label_create(cam_btn_);
    lv_label_set_text(cam_btn_label_, "镜头");
    lv_obj_set_style_text_font(cam_btn_label_, text_font, 0);
    lv_obj_set_style_text_color(cam_btn_label_, lv_color_hex(0xB8D7FF), 0);

    mute_label_ = lv_label_create(right_cluster);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lv_color_hex(0xFFD166), 0);

    battery_label_ = lv_label_create(right_cluster);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lv_color_hex(0xD6E8FF), 0);

    // Center overlay status / notification bar
    status_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(status_bar_);
    lv_obj_set_size(status_bar_, 580, 54);
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_remove_flag(status_bar_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, 560);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lv_color_hex(0x00FFA3), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_center(notification_label_);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, 560);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(0xEAF4FF), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_center(status_label_);

    // Bottom Subtitle Capsule (shows live user / Xiaozhi speech cleanly without blocking mouth)
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(bottom_bar_);
    lv_obj_set_width(bottom_bar_, 1060);
    lv_obj_set_height(bottom_bar_, LV_SIZE_CONTENT);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_set_style_radius(bottom_bar_, 24, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lv_color_hex(0x0E1729), 0);
    lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_80, 0);
    lv_obj_set_style_border_width(bottom_bar_, 1, 0);
    lv_obj_set_style_border_color(bottom_bar_, lv_color_hex(0x23446E), 0);
    lv_obj_set_style_pad_top(bottom_bar_, 10, 0);
    lv_obj_set_style_pad_bottom(bottom_bar_, 10, 0);
    lv_obj_set_style_pad_left(bottom_bar_, 24, 0);
    lv_obj_set_style_pad_right(bottom_bar_, 24, 0);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(bottom_bar_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_obj_set_width(chat_message_label_, 1010);
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xF0F7FF), 0);
    lv_label_set_text(chat_message_label_, "");

    // Live H2-Mirrored 320x180 Camera PiP Card (top-right under top bar, toggled by "镜头" button)
    const size_t pip_bytes = Tab5FaceTracker::kFrameBytes;
    pip_buf_ = static_cast<uint16_t*>(
        heap_caps_aligned_calloc(64, pip_bytes, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pip_buf_ != nullptr) {
        pip_dsc_ = {};
        pip_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        pip_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        pip_dsc_.header.w = Tab5FaceTracker::kFrameW;
        pip_dsc_.header.h = Tab5FaceTracker::kFrameH;
        pip_dsc_.header.stride = Tab5FaceTracker::kFrameW * sizeof(uint16_t);
        pip_dsc_.data_size = pip_bytes;
        pip_dsc_.data = reinterpret_cast<const uint8_t*>(pip_buf_);

        pip_card_ = lv_obj_create(screen);
        lv_obj_remove_style_all(pip_card_);
        lv_obj_set_size(pip_card_, Tab5FaceTracker::kFrameW + 8, Tab5FaceTracker::kFrameH + 8);
        lv_obj_align(pip_card_, LV_ALIGN_TOP_RIGHT, -18, 64);
        lv_obj_set_style_radius(pip_card_, 14, 0);
        lv_obj_set_style_bg_color(pip_card_, lv_color_hex(0x0D1A2D), 0);
        lv_obj_set_style_bg_opa(pip_card_, LV_OPA_90, 0);
        lv_obj_set_style_border_width(pip_card_, 2, 0);
        lv_obj_set_style_border_color(pip_card_, lv_color_hex(0x00E5FF), 0);
        lv_obj_set_style_clip_corner(pip_card_, true, 0);
        lv_obj_add_flag(pip_card_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE));
        lv_obj_add_event_cb(pip_card_, OnCamToggleCb, LV_EVENT_CLICKED, this);

        pip_img_ = lv_image_create(pip_card_);
        lv_image_set_src(pip_img_, &pip_dsc_);
        lv_obj_center(pip_img_);
        lv_obj_add_flag(pip_img_, LV_OBJ_FLAG_EVENT_BUBBLE);

        pip_info_label_ = lv_label_create(pip_card_);
        lv_label_set_text(pip_info_label_, "H2 320x180");
        lv_obj_set_style_text_color(pip_info_label_, lv_color_hex(0x00FFA3), 0);
        lv_obj_align(pip_info_label_, LV_ALIGN_BOTTOM_LEFT, 10, -6);
    }

    // Snapshot image preview (used when Xiaozhi MCP camera.take_photo runs)
    preview_image_ = lv_image_create(screen);
    lv_obj_align(preview_image_, LV_ALIGN_TOP_LEFT, 18, 64);
    lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);

    // Low battery warning popup
    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, 520, 64);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -96);
    lv_obj_set_style_bg_color(low_battery_popup_, lv_color_hex(0xC62828), 0);
    lv_obj_set_style_radius(low_battery_popup_, 20, 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    // Initial mouth render + 30 FPS expressive face animation timer
    RenderMouthCanvas(0.0f, 0.22f, 1.0f, 0, 0x00E5FF, 0.0f);
    anim_timer_ = lv_timer_create(AnimTimerCb, 33, this);
}

void Tab5FaceDisplay::OnFaceTapCb(lv_event_t* e) {
    (void)e;
    auto& app = Application::GetInstance();
    ESP_LOGI(TAG, "Face tapped: toggling Xiaozhi chat state");
    app.ToggleChatState();
}

void Tab5FaceDisplay::OnCamToggleCb(lv_event_t* e) {
    auto* self = static_cast<Tab5FaceDisplay*>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->TogglePipPreview();
    }
}

void Tab5FaceDisplay::TogglePipPreview() {
    pip_visible_ = !pip_visible_;
    if (tracker_ != nullptr) {
        tracker_->SetPreviewWanted(pip_visible_);
    }
    if (pip_card_ != nullptr) {
        if (pip_visible_) {
            lv_obj_remove_flag(pip_card_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(cam_btn_, lv_color_hex(0x00695C), 0);
            lv_obj_set_style_border_color(cam_btn_, lv_color_hex(0x00FFA3), 0);
        } else {
            lv_obj_add_flag(pip_card_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(cam_btn_, lv_color_hex(0x162640), 0);
            lv_obj_set_style_border_color(cam_btn_, lv_color_hex(0x2E5388), 0);
        }
    }
}

Tab5FaceDisplay::FaceTargetStyle Tab5FaceDisplay::StyleForPreset(EmotionPreset preset) const {
    FaceTargetStyle s{};
    switch (preset) {
        case EmotionPreset::kHappy:
            s.primary_hex = 0x00F5D4;
            s.lower_lid_l = 0.44f;
            s.lower_lid_r = 0.44f;
            s.blush_opa = 0.45f;
            s.mouth_curve = 0.78f;
            s.mouth_width = 1.12f;
            break;
        case EmotionPreset::kLaughing:
            s.primary_hex = 0x00FFA3;
            s.lower_lid_l = 0.58f;
            s.lower_lid_r = 0.58f;
            s.upper_lid_l = 0.14f;
            s.upper_lid_r = 0.14f;
            s.blush_opa = 0.60f;
            s.mouth_curve = 0.95f;
            s.mouth_base_open = 0.62f;
            s.mouth_width = 1.18f;
            s.mouth_shape = 1;  // Open laughing D-mouth
            break;
        case EmotionPreset::kFunny:
            s.primary_hex = 0xFFD166;
            s.lower_lid_l = 0.50f;
            s.lower_lid_r = 0.25f;
            s.pupil_scale = 1.12f;
            s.blush_opa = 0.45f;
            s.mouth_curve = 0.72f;
            s.mouth_shape = 4;  // Cute cat W-smile
            break;
        case EmotionPreset::kDelicious:
            s.primary_hex = 0xFF9F1C;
            s.lower_lid_l = 0.50f;
            s.lower_lid_r = 0.50f;
            s.blush_opa = 0.55f;
            s.mouth_curve = 0.85f;
            s.mouth_base_open = 0.42f;
            s.mouth_shape = 1;
            break;
        case EmotionPreset::kLoving:
            s.primary_hex = 0xFF5E9E;
            s.pupil_hex = 0x3A0820;
            s.pupil_scale = 1.16f;
            s.lower_lid_l = 0.42f;
            s.lower_lid_r = 0.42f;
            s.blush_opa = 0.75f;
            s.mouth_curve = 0.72f;
            s.badge_text = "♥";
            break;
        case EmotionPreset::kKissy:
            s.primary_hex = 0xFF6BA9;
            s.pupil_hex = 0x3A0820;
            s.upper_lid_l = 0.18f;
            s.upper_lid_r = 0.78f;  // Cute wink + kiss!
            s.lower_lid_l = 0.30f;
            s.lower_lid_r = 0.22f;
            s.blush_opa = 0.72f;
            s.mouth_shape = 3;  // Kissy small 'o'
            s.badge_text = "♥";
            break;
        case EmotionPreset::kAngry:
            s.primary_hex = 0xFF3B30;
            s.pupil_hex = 0x2B0505;
            s.pupil_scale = 0.82f;
            s.upper_lid_l = 0.28f;
            s.upper_lid_r = 0.28f;
            s.brow_show = 1;
            s.brow_deg10_l = 180;   // +18 deg inward angry slant
            s.brow_deg10_r = -180;  // -18 deg inward angry slant
            s.mouth_curve = -0.68f;
            s.mouth_width = 0.92f;
            s.mouth_shape = 5;  // Angry tense frown
            s.badge_text = "!";
            break;
        case EmotionPreset::kSad:
            s.primary_hex = 0x4DA3FF;
            s.pupil_hex = 0x061A33;
            s.upper_lid_l = 0.30f;
            s.upper_lid_r = 0.30f;
            s.brow_show = 1;
            s.brow_deg10_l = -150;  // -15 deg outward sad droop
            s.brow_deg10_r = 150;   // +15 deg outward sad droop
            s.mouth_curve = -0.62f;
            s.mouth_width = 0.85f;
            break;
        case EmotionPreset::kCrying:
            s.primary_hex = 0x3A96FF;
            s.pupil_hex = 0x061A33;
            s.upper_lid_l = 0.36f;
            s.upper_lid_r = 0.36f;
            s.lower_lid_l = 0.16f;
            s.lower_lid_r = 0.16f;
            s.brow_show = 1;
            s.brow_deg10_l = -165;
            s.brow_deg10_r = 165;
            s.show_tears = true;
            s.mouth_curve = -0.78f;
            s.mouth_base_open = 0.24f;
            s.mouth_width = 0.88f;
            break;
        case EmotionPreset::kEmbarrassed:
            s.primary_hex = 0x5CE1E6;
            s.upper_lid_l = 0.24f;
            s.upper_lid_r = 0.24f;
            s.lower_lid_l = 0.22f;
            s.lower_lid_r = 0.22f;
            s.brow_show = 1;
            s.brow_deg10_l = -110;
            s.brow_deg10_r = 110;
            s.blush_opa = 0.80f;
            s.mouth_curve = -0.18f;
            s.mouth_width = 0.76f;
            s.mouth_shape = 4;
            break;
        case EmotionPreset::kSurprised:
            s.primary_hex = 0x2CEAA3;
            s.eye_scale_h = 1.10f;
            s.pupil_scale = 1.14f;
            s.mouth_shape = 2;  // 'O' mouth
            s.mouth_base_open = 0.58f;
            s.badge_text = "!";
            break;
        case EmotionPreset::kShocked:
            s.primary_hex = 0xFFE66D;
            s.eye_scale_h = 1.12f;
            s.pupil_scale = 0.68f;  // Contracted shocked pupils!
            s.mouth_shape = 2;
            s.mouth_base_open = 0.78f;
            s.badge_text = "!!";
            break;
        case EmotionPreset::kThinking:
            s.primary_hex = 0xA991FF;
            s.upper_lid_l = 0.42f;  // Asymmetric thinking squint
            s.upper_lid_r = 0.06f;
            s.lower_lid_l = 0.14f;
            s.brow_show = 1;
            s.brow_deg10_l = 50;
            s.brow_deg10_r = -90;
            s.mouth_curve = 0.05f;
            s.mouth_width = 0.74f;
            s.badge_text = "...";
            break;
        case EmotionPreset::kConfused:
            s.primary_hex = 0xB388FF;
            s.upper_lid_l = 0.08f;
            s.upper_lid_r = 0.44f;
            s.brow_show = 1;
            s.brow_deg10_l = -120;
            s.brow_deg10_r = -60;
            s.mouth_curve = -0.22f;
            s.mouth_width = 0.80f;
            s.badge_text = "?";
            break;
        case EmotionPreset::kWinking:
            s.primary_hex = 0x00F5D4;
            s.upper_lid_l = 0.04f;
            s.upper_lid_r = 0.84f;  // Right eye winked shut
            s.lower_lid_l = 0.24f;
            s.lower_lid_r = 0.34f;
            s.blush_opa = 0.48f;
            s.mouth_curve = 0.72f;
            break;
        case EmotionPreset::kCool:
        case EmotionPreset::kConfident:
            s.primary_hex = 0x00D2FF;
            s.upper_lid_l = 0.34f;
            s.upper_lid_r = 0.34f;
            s.brow_show = 1;
            s.brow_deg10_l = 75;
            s.brow_deg10_r = -75;
            s.mouth_curve = 0.48f;
            s.mouth_width = 1.05f;
            break;
        case EmotionPreset::kRelaxed:
            s.primary_hex = 0x48CAE4;
            s.upper_lid_l = 0.28f;
            s.upper_lid_r = 0.28f;
            s.lower_lid_l = 0.30f;
            s.lower_lid_r = 0.30f;
            s.mouth_curve = 0.52f;
            break;
        case EmotionPreset::kSleepy:
            s.primary_hex = 0x5E81AC;
            s.upper_lid_l = 0.68f;
            s.upper_lid_r = 0.68f;
            s.mouth_shape = 3;
            s.mouth_base_open = 0.22f;
            s.badge_text = "Zzz";
            break;
        case EmotionPreset::kSilly:
            s.primary_hex = 0x72EFDD;
            s.pupil_scale = 1.15f;
            s.lower_lid_l = 0.32f;
            s.lower_lid_r = 0.32f;
            s.blush_opa = 0.42f;
            s.mouth_shape = 4;  // Cat W-mouth
            s.mouth_curve = 0.65f;
            break;
        case EmotionPreset::kNeutral:
        default:
            s.primary_hex = 0x00E5FF;
            s.mouth_curve = 0.24f;
            break;
    }
    return s;
}

bool Tab5FaceDisplay::SetEmotion(const char* emotion) {
    if (emotion == nullptr || emotion[0] == '\0') {
        return false;
    }
    EmotionPreset next = EmotionPreset::kNeutral;
    bool known = true;
    if (std::strcmp(emotion, "neutral") == 0 || std::strcmp(emotion, "robot_2") == 0) {
        next = EmotionPreset::kNeutral;
    } else if (std::strcmp(emotion, "happy") == 0) {
        next = EmotionPreset::kHappy;
    } else if (std::strcmp(emotion, "laughing") == 0) {
        next = EmotionPreset::kLaughing;
    } else if (std::strcmp(emotion, "funny") == 0) {
        next = EmotionPreset::kFunny;
    } else if (std::strcmp(emotion, "sad") == 0) {
        next = EmotionPreset::kSad;
    } else if (std::strcmp(emotion, "angry") == 0) {
        next = EmotionPreset::kAngry;
    } else if (std::strcmp(emotion, "crying") == 0) {
        next = EmotionPreset::kCrying;
    } else if (std::strcmp(emotion, "loving") == 0) {
        next = EmotionPreset::kLoving;
    } else if (std::strcmp(emotion, "embarrassed") == 0) {
        next = EmotionPreset::kEmbarrassed;
    } else if (std::strcmp(emotion, "surprised") == 0) {
        next = EmotionPreset::kSurprised;
    } else if (std::strcmp(emotion, "shocked") == 0) {
        next = EmotionPreset::kShocked;
    } else if (std::strcmp(emotion, "thinking") == 0) {
        next = EmotionPreset::kThinking;
    } else if (std::strcmp(emotion, "winking") == 0) {
        next = EmotionPreset::kWinking;
    } else if (std::strcmp(emotion, "cool") == 0) {
        next = EmotionPreset::kCool;
    } else if (std::strcmp(emotion, "relaxed") == 0) {
        next = EmotionPreset::kRelaxed;
    } else if (std::strcmp(emotion, "delicious") == 0) {
        next = EmotionPreset::kDelicious;
    } else if (std::strcmp(emotion, "kissy") == 0) {
        next = EmotionPreset::kKissy;
    } else if (std::strcmp(emotion, "confident") == 0) {
        next = EmotionPreset::kConfident;
    } else if (std::strcmp(emotion, "sleepy") == 0) {
        next = EmotionPreset::kSleepy;
    } else if (std::strcmp(emotion, "silly") == 0) {
        next = EmotionPreset::kSilly;
    } else if (std::strcmp(emotion, "confused") == 0) {
        next = EmotionPreset::kConfused;
    } else {
        known = false;
    }

    if (!known) {
        ESP_LOGW(TAG, "Unknown emotion '%s', keeping current preset", emotion);
        return false;
    }

    DisplayLockGuard lock(this);
    preset_ = next;
    emotion_name_ = emotion;
    ESP_LOGI(TAG, "Emotion -> %s", emotion);
    return true;
}

void Tab5FaceDisplay::RenderMouthCanvas(float open_amt, float curve, float width_scale,
                                        uint8_t shape, uint32_t color_hex, float phase) {
    if (mouth_buf_ == nullptr || mouth_img_ == nullptr) {
        return;
    }

    int sig = (static_cast<int>(open_amt * 50.0f) & 0x7F) |
              ((static_cast<int>((curve + 1.2f) * 40.0f) & 0xFF) << 7) |
              ((static_cast<int>(width_scale * 40.0f) & 0x7F) << 15) |
              ((shape & 0x7) << 22) |
              (static_cast<int>((color_hex >> 4) & 0xFF) << 25);
    if (shape != 5 && open_amt < 0.04f && sig == last_mouth_sig_) {
        return;
    }
    last_mouth_sig_ = sig;

    constexpr uint8_t bg_r = 0x07, bg_g = 0x0B, bg_b = 0x14;
    const uint8_t fg_r = static_cast<uint8_t>((color_hex >> 16) & 0xFF);
    const uint8_t fg_g = static_cast<uint8_t>((color_hex >> 8) & 0xFF);
    const uint8_t fg_b = static_cast<uint8_t>(color_hex & 0xFF);

    std::fill_n(mouth_buf_, kMouthW * kMouthH, kBgRgb565);

    const float cx = kMouthW * 0.5f;
    const float cy = kMouthH * 0.48f;

    // Shape 2 ('O' surprised) or Shape 3 ('o' kissy / sleepy) when not wide-speaking
    if ((shape == 2 || shape == 3) && open_amt < 0.28f) {
        float rx = (shape == 3) ? 20.0f : (34.0f + open_amt * 22.0f);
        float ry = (shape == 3) ? (16.0f + open_amt * 14.0f) : (28.0f + open_amt * 26.0f);
        int x0 = std::max(0, static_cast<int>(cx - rx - 8));
        int x1 = std::min(kMouthW - 1, static_cast<int>(cx + rx + 8));
        int y0 = std::max(0, static_cast<int>(cy - ry - 8));
        int y1 = std::min(kMouthH - 1, static_cast<int>(cy + ry + 8));
        for (int y = y0; y <= y1; ++y) {
            uint16_t* row = mouth_buf_ + y * kMouthW;
            float dy = (y - cy) / ry;
            for (int x = x0; x <= x1; ++x) {
                float dx = (x - cx) / rx;
                float r = std::sqrt(dx * dx + dy * dy);
                if (r < 0.80f) {
                    // Inner dark oral cavity + subtle coral tongue at bottom
                    bool is_tongue = (dy > 0.28f && (dx * dx + (dy - 0.55f) * (dy - 0.55f)) < 0.36f);
                    row[x] = is_tongue ? Rgb888To565(225, 82, 118) : Rgb888To565(18, 10, 24);
                } else if (r < 1.14f) {
                    float edge = 1.0f - std::fabs(r - 0.96f) / 0.18f;
                    int a = static_cast<int>(std::clamp(edge, 0.0f, 1.0f) * 256.0f);
                    row[x] = BlendRgb565(bg_r, bg_g, bg_b, fg_r, fg_g, fg_b, a);
                }
            }
        }
        lv_obj_invalidate(mouth_img_);
        return;
    }

    // General expressive & lip-synced mouth:
    // Parameterized upper lip y_top(u) and lower lip y_bot(u) across normalized horizontal u in [-1..+1].
    float half_w = std::clamp(86.0f * width_scale - open_amt * 14.0f, 44.0f, 128.0f);
    float bend = -curve * 24.0f;  // curve > 0 => corners lift upward (y decreases at |u|=1 => smile!)
    float cavity_h = open_amt * 58.0f;
    if (shape == 1 && cavity_h < 28.0f) {
        cavity_h = 28.0f;  // Open laughing D-smile
    }

    int x_min = std::max(2, static_cast<int>(cx - half_w - 8));
    int x_max = std::min(kMouthW - 3, static_cast<int>(cx + half_w + 8));

    for (int x = x_min; x <= x_max; ++x) {
        float u = (x - cx) / half_w;
        float au = std::fabs(u);
        if (au > 1.06f) {
            continue;
        }
        float u_clamped = std::clamp(u, -1.0f, 1.0f);
        float arch = u_clamped * u_clamped;  // 0 at center, 1 at corners

        // Optional cat 'W' wave or angry tense wave when closed/lightly open
        float wave = 0.0f;
        if (shape == 4 && open_amt < 0.25f) {
            // Cat 'ω' double-arch smile!
            wave = -10.0f * (1.0f - std::fabs(std::fabs(u_clamped) - 0.48f) * 2.0f);
        } else if (shape == 5 && open_amt < 0.22f) {
            wave = std::sin(u_clamped * 6.28f + phase) * 2.2f;
        }

        float envelope = std::max(0.0f, 1.0f - arch);  // Jaw opens widest at center, tapers to corners
        float center_line = cy - bend * 0.35f + bend * arch + wave;

        float y_top = center_line - cavity_h * 0.36f * envelope;
        float y_bot = center_line + cavity_h * 0.68f * envelope;
        if (shape == 1 && open_amt < 0.35f) {
            // Classic anime/robot happy 'D' mouth: flat smiling upper lip, deep rounded lower lip
            y_top = cy - 8.0f + bend * 0.35f * arch;
            y_bot = y_top + (cavity_h + 10.0f) * std::sqrt(std::max(0.0f, 1.0f - arch));
        }

        const float lip_thick = (au > 0.94f) ? (4.5f * (1.07f - au) / 0.13f) : 4.6f;
        int y0 = std::max(1, static_cast<int>(y_top - lip_thick - 3.0f));
        int y1 = std::min(kMouthH - 2, static_cast<int>(y_bot + lip_thick + 3.0f));

        for (int y = y0; y <= y1; ++y) {
            uint16_t* px = &mouth_buf_[y * kMouthW + x];
            if (cavity_h > 4.5f && y > y_top + 1.4f && y < y_bot - 1.4f) {
                // Inside open mouth: dark cavity + warm coral tongue on lower portion
                float rel_y = (y - y_top) / std::max(1.0f, y_bot - y_top);
                float tongue_dome = 0.56f + 0.18f * arch;
                if (rel_y > tongue_dome && au < 0.72f) {
                    *px = Rgb888To565(235, 86, 122);
                } else {
                    *px = Rgb888To565(18, 10, 24);
                }
            } else {
                float d_top = std::fabs(y - y_top);
                float d_bot = std::fabs(y - y_bot);
                float d = (cavity_h <= 4.5f) ? std::fabs(y - center_line) : std::min(d_top, d_bot);
                if (d < lip_thick + 1.4f) {
                    float cov = std::clamp((lip_thick + 1.2f - d) / 1.6f, 0.0f, 1.0f);
                    int a = static_cast<int>(cov * 256.0f);
                    *px = BlendRgb565(bg_r, bg_g, bg_b, fg_r, fg_g, fg_b, a);
                }
            }
        }
    }

    lv_obj_invalidate(mouth_img_);
}

void Tab5FaceDisplay::AnimTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<Tab5FaceDisplay*>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->TickAnimation();
    }
}

void Tab5FaceDisplay::TickAnimation() {
    if (!setup_ui_called_) {
        return;
    }

    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    const auto dev_state = Application::GetInstance().GetDeviceState();

    // 1. Face-tracking gaze target (with velocity extrapolation for zero-lag 30FPS tracking!)
    float target_gx = 0.0f;
    float target_gy = 0.0f;
    bool face_locked = false;

    if (tracker_ != nullptr) {
        Tab5FaceState fs = tracker_->GetState();
        if (fs.detected) {
            face_locked = true;
            float dt = std::clamp((now_ms - fs.update_ms) * 0.001f, 0.0f, 0.16f);
            float pred_x = std::clamp(fs.cx + fs.vx * dt, 0.0f, 1.0f);
            float pred_y = std::clamp(fs.cy + fs.vy * dt, 0.0f, 1.0f);
            // Map normalized screen [0..1] -> [-1..+1] gaze vector with comfortable sensitivity gain
            target_gx = std::clamp((pred_x - 0.5f) * 2.35f, -1.0f, 1.0f);
            target_gy = std::clamp((pred_y - 0.5f) * 2.15f, -1.0f, 1.0f);
        }
    }

    if (!face_locked) {
        // Gentle lifelike idle gaze wandering when nobody is in front of the camera
        if (now_ms >= next_idle_saccade_ms_) {
            next_idle_saccade_ms_ = now_ms + 1800 + (esp_random() % 2400);
            if ((esp_random() % 100) < 40) {
                idle_target_x_ = 0.0f;
                idle_target_y_ = 0.0f;
            } else {
                idle_target_x_ = (static_cast<int>(esp_random() % 140) - 70) / 100.0f;
                idle_target_y_ = (static_cast<int>(esp_random() % 80) - 40) / 100.0f;
            }
        }
        target_gx = idle_target_x_;
        target_gy = idle_target_y_;
    }

    // Bias gaze slightly upward when thinking
    if (preset_ == EmotionPreset::kThinking) {
        target_gy = std::clamp(target_gy - 0.32f, -1.0f, 1.0f);
        if (!face_locked) {
            target_gx = 0.42f;
        }
    }

    float gaze_rate = face_locked ? 0.34f : 0.12f;
    cur_gaze_x_ = LerpF(cur_gaze_x_, target_gx, gaze_rate);
    cur_gaze_y_ = LerpF(cur_gaze_y_, target_gy, gaze_rate);

    // Update top-left Face Lock indicator pill only on state change
    if (face_locked != last_face_locked_) {
        last_face_locked_ = face_locked;
        if (face_lock_dot_ != nullptr && face_lock_label_ != nullptr) {
            lv_obj_set_style_bg_color(
                face_lock_dot_, lv_color_hex(face_locked ? 0x00FFA3 : 0x6C84A6), 0);
            lv_label_set_text(face_lock_label_, face_locked ? "人脸锁定" : "巡航中");
            lv_obj_set_style_text_color(
                face_lock_label_, lv_color_hex(face_locked ? 0x00FFA3 : 0x9AB4D8), 0);
        }
    }

    // 2. Natural blinking state machine
    if (!blinking_ && now_ms >= next_blink_ms_) {
        blinking_ = true;
        blink_start_ms_ = now_ms;
    }
    float blink_lid = 0.0f;
    if (blinking_) {
        uint32_t elapsed = now_ms - blink_start_ms_;
        const uint32_t blink_dur = (preset_ == EmotionPreset::kSleepy) ? 320 : 165;
        if (elapsed < blink_dur / 2) {
            blink_lid = static_cast<float>(elapsed) / static_cast<float>(blink_dur / 2);
        } else if (elapsed < blink_dur) {
            blink_lid = 1.0f - static_cast<float>(elapsed - blink_dur / 2) /
                                   static_cast<float>(blink_dur - blink_dur / 2);
        } else {
            blinking_ = false;
            if (double_blink_pending_) {
                double_blink_pending_ = false;
                next_blink_ms_ = now_ms + 130;
            } else {
                double_blink_pending_ = ((esp_random() % 100) < 22);
                next_blink_ms_ = now_ms + 2600 + (esp_random() % 2800);
            }
        }
    }

    // 3. Target style from current Xiaozhi emotion + device state accent
    FaceTargetStyle target = StyleForPreset(preset_);
    if (dev_state == kDeviceStateListening && preset_ == EmotionPreset::kNeutral) {
        // Attentive emerald tint & slightly wider alert eyes while listening to user!
        target.primary_hex = 0x00FFA3;
        target.eye_scale_h = 1.05f;
        target.pupil_scale = 1.08f;
        target.mouth_curve = 0.42f;
    }

    // Smoothly interpolate eyelid, pupil, and cheek morphing
    cur_upper_l_ = LerpF(cur_upper_l_, target.upper_lid_l, 0.24f);
    cur_upper_r_ = LerpF(cur_upper_r_, target.upper_lid_r, 0.24f);
    cur_lower_l_ = LerpF(cur_lower_l_, target.lower_lid_l, 0.24f);
    cur_lower_r_ = LerpF(cur_lower_r_, target.lower_lid_r, 0.24f);
    cur_eye_scale_h_ = LerpF(cur_eye_scale_h_, target.eye_scale_h, 0.22f);
    cur_pupil_scale_ = LerpF(cur_pupil_scale_, target.pupil_scale, 0.24f);
    cur_blush_ = LerpF(cur_blush_, target.blush_opa, 0.16f);

    const float eff_upper_l = std::max(cur_upper_l_, blink_lid);
    const float eff_upper_r = std::max(cur_upper_r_, blink_lid);

    // Apply primary iris/aura color when changed
    if (target.primary_hex != last_applied_color_) {
        last_applied_color_ = target.primary_hex;
        lv_color_t c_main = lv_color_hex(target.primary_hex);
        uint32_t dark_grad = ((target.primary_hex >> 1) & 0x7F7F7F);
        lv_color_t c_grad = lv_color_hex(dark_grad);
        lv_color_t c_pupil = lv_color_hex(target.pupil_hex);

        for (EyeWidgets* ew : {&left_eye_, &right_eye_}) {
            lv_obj_set_style_bg_color(ew->iris, c_main, 0);
            lv_obj_set_style_bg_grad_color(ew->iris, c_grad, 0);
            lv_obj_set_style_bg_color(ew->aura, c_main, 0);
            lv_obj_set_style_bg_color(ew->pupil, c_pupil, 0);
            lv_obj_set_style_border_color(ew->brow, c_main, 0);
        }
        lv_obj_set_style_bg_color(ambient_glow_, c_main, 0);
    }

    // Apply physical gaze translation + parallax to both eyes
    const int iris_dx = static_cast<int>(cur_gaze_x_ * 42.0f);
    const int iris_dy = static_cast<int>(cur_gaze_y_ * 30.0f);
    const int pupil_dx = static_cast<int>(cur_gaze_x_ * 22.0f);
    const int pupil_dy = static_cast<int>(cur_gaze_y_ * 15.0f);

    const int iris_h = std::clamp(static_cast<int>(kIrisBaseH * cur_eye_scale_h_), 160, kSocketH - 6);
    const int pupil_w = std::clamp(static_cast<int>(kPupilBaseW * cur_pupil_scale_), 54, 148);
    const int pupil_h = std::clamp(static_cast<int>(kPupilBaseH * cur_pupil_scale_), 58, 156);

    auto update_eye = [&](EyeWidgets& ew, float upper_cov, float lower_cov, int16_t brow_deg10) {
        lv_obj_set_size(ew.iris, kIrisBaseW, iris_h);
        lv_obj_align(ew.iris, LV_ALIGN_CENTER, iris_dx, iris_dy);

        lv_obj_set_size(ew.pupil, pupil_w, pupil_h);
        lv_obj_align(ew.pupil, LV_ALIGN_CENTER, pupil_dx, pupil_dy);

        lv_obj_align(ew.spec_main, LV_ALIGN_CENTER, pupil_dx / 2 - 36, pupil_dy / 2 - 40);
        lv_obj_align(ew.spec_sub, LV_ALIGN_CENTER, pupil_dx / 2 + 34, pupil_dy / 2 + 38);

        int upper_y = -static_cast<int>((kSocketH + 12) * (1.0f - std::clamp(upper_cov, 0.0f, 1.0f)));
        lv_obj_set_pos(ew.upper_lid, -8, upper_y);

        int lower_y = kSocketH - static_cast<int>(kSocketH * std::clamp(lower_cov, 0.0f, 0.85f));
        lv_obj_set_pos(ew.lower_lid, -15, lower_y);

        if (target.brow_show) {
            lv_obj_remove_flag(ew.brow, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_transform_rotation(ew.brow, brow_deg10, 0);
        } else {
            lv_obj_add_flag(ew.brow, LV_OBJ_FLAG_HIDDEN);
        }
    };

    update_eye(left_eye_, eff_upper_l, cur_lower_l_, target.brow_deg10_l);
    update_eye(right_eye_, eff_upper_r, cur_lower_r_, target.brow_deg10_r);

    // Blush cheeks, tears & floating emotion badge
    lv_opa_t cheek_opa = static_cast<lv_opa_t>(std::clamp(cur_blush_ * 140.0f, 0.0f, 150.0f));
    lv_obj_set_style_bg_opa(left_cheek_, cheek_opa, 0);
    lv_obj_set_style_bg_opa(right_cheek_, cheek_opa, 0);

    float phase = now_ms * 0.008f;
    if (target.show_tears) {
        int tear_bob = static_cast<int>(std::sin(phase * 1.4f) * 8.0f);
        lv_obj_remove_flag(left_tear_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(right_tear_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(left_tear_, kLeftEyeCenterX - 115, kEyesCenterY + 116 + tear_bob);
        lv_obj_set_pos(right_tear_, kRightEyeCenterX + 91, kEyesCenterY + 116 - tear_bob);
    } else {
        lv_obj_add_flag(left_tear_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(right_tear_, LV_OBJ_FLAG_HIDDEN);
    }

    if (emotion_badge_ != nullptr) {
        if (std::strcmp(lv_label_get_text(emotion_badge_), target.badge_text) != 0) {
            lv_label_set_text(emotion_badge_, target.badge_text);
        }
        if (target.badge_text[0] != '\0') {
            int badge_bob = static_cast<int>(std::sin(phase) * 6.0f);
            lv_obj_set_pos(emotion_badge_, kRightEyeCenterX + 142, kEyesCenterY - 148 + badge_bob);
        }
    }

    // 4. Mouth lip-sync & emotional expression
    float target_mouth_open = target.mouth_base_open;
    uint8_t mouth_shape = target.mouth_shape;
    if (dev_state == kDeviceStateSpeaking) {
        uint8_t pcm_level = Tab5AudioCodec::GetCurrentMouthLevel();  // 0..100 real-time audio envelope
        float speech_env = pcm_level / 100.0f;
        // Organic syllable cadence modulation while actively voicing
        if (speech_env > 0.06f) {
            float syllable_mod = 0.82f + 0.24f * std::sin(now_ms * 0.026f);
            target_mouth_open = std::clamp(speech_env * syllable_mod, 0.10f, 1.0f);
        } else {
            target_mouth_open = 0.04f;
        }
        // When actively speaking, switch kissy/W static mouth into expressive speaking mouth
        if (mouth_shape == 3 || mouth_shape == 4 || mouth_shape == 5) {
            mouth_shape = 0;
        }
    } else if (dev_state == kDeviceStateListening) {
        // Subtle attentive breathing pulse while listening
        target_mouth_open = std::max(target_mouth_open, 0.05f + 0.04f * std::sin(phase * 1.3f));
    }

    float open_rate = (target_mouth_open > cur_mouth_open_) ? 0.55f : 0.34f;
    cur_mouth_open_ = LerpF(cur_mouth_open_, target_mouth_open, open_rate);
    cur_mouth_curve_ = LerpF(cur_mouth_curve_, target.mouth_curve, 0.22f);
    cur_mouth_width_ = LerpF(cur_mouth_width_, target.mouth_width, 0.22f);

    RenderMouthCanvas(cur_mouth_open_, cur_mouth_curve_, cur_mouth_width_, mouth_shape,
                      target.primary_hex, phase);

    // 5. Refresh live H2-mirrored camera PiP preview if user toggled it open
    if (pip_visible_ && tracker_ != nullptr && pip_buf_ != nullptr && pip_img_ != nullptr) {
        if (tracker_->CopyPreviewFrame(pip_buf_, &pip_last_seq_)) {
            lv_obj_invalidate(pip_img_);
            Tab5FaceState fs = tracker_->GetState();
            char info[48];
            std::snprintf(info, sizeof(info), "AI %.0fFPS  %lums", fs.ai_fps,
                          static_cast<unsigned long>(fs.infer_ms));
            lv_label_set_text(pip_info_label_, info);
        } else if (pip_last_seq_ == 0 && pip_info_label_ != nullptr) {
            int cs = tracker_->GetCameraStatus();
            const char* msg = (cs == 0) ? "未检测到镜头" : ((cs == 3) ? "PPA采样异常" : "镜头预热中...");
            if (std::strcmp(lv_label_get_text(pip_info_label_), msg) != 0) {
                lv_label_set_text(pip_info_label_, msg);
            }
        }
    }
}

void Tab5FaceDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        return;
    }
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || bottom_bar_ == nullptr) {
        return;
    }
    if (content == nullptr || content[0] == '\0') {
        lv_label_set_text(chat_message_label_, "");
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    // Color-code subtitle capsule border for User vs Xiaozhi vs System
    if (role != nullptr && std::strcmp(role, "user") == 0) {
        lv_obj_set_style_border_color(bottom_bar_, lv_color_hex(0x00FFA3), 0);
        lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xB9FFE3), 0);
    } else if (role != nullptr && std::strcmp(role, "system") == 0) {
        lv_obj_set_style_border_color(bottom_bar_, lv_color_hex(0xFFD166), 0);
        lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xFFE8A3), 0);
    } else {
        lv_obj_set_style_border_color(bottom_bar_, lv_color_hex(0x00E5FF), 0);
        lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xF0F7FF), 0);
    }

    lv_label_set_text(chat_message_label_, content);
    if (!hide_subtitle_) {
        lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, -16);
    }
}

void Tab5FaceDisplay::RemoveChatMessage(const char* role, const char* content) {
    (void)role;
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || bottom_bar_ == nullptr || content == nullptr) {
        return;
    }
    if (std::strcmp(lv_label_get_text(chat_message_label_), content) == 0) {
        lv_label_set_text(chat_message_label_, "");
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}

void Tab5FaceDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, "");
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}

void Tab5FaceDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (preview_image_ == nullptr) {
        return;
    }
    if (image == nullptr) {
        esp_timer_stop(preview_timer_);
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        preview_image_cached_.reset();
        return;
    }
    preview_image_cached_ = std::move(image);
    lv_image_set_src(preview_image_, preview_image_cached_->image_dsc());
    lv_image_set_scale(preview_image_, 128);  // 50% compact thumbnail in top-left corner
    lv_obj_align(preview_image_, LV_ALIGN_TOP_LEFT, 18, 64);
    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    esp_timer_stop(preview_timer_);
    ESP_ERROR_CHECK(esp_timer_start_once(preview_timer_, PREVIEW_IMAGE_DURATION_MS * 1000));
}

void Tab5FaceDisplay::SetTheme(Theme* theme) {
    if (theme == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    auto* lvgl_theme = static_cast<LvglTheme*>(theme);
    current_theme_ = theme;

    // Rebind loaded Chinese/CJK text font from assets partition to all text labels!
    if (lvgl_theme->text_font() != nullptr && lvgl_theme->text_font()->font() != nullptr) {
        const lv_font_t* tf = lvgl_theme->text_font()->font();
        lv_obj_set_style_text_font(lv_screen_active(), tf, 0);
        for (lv_obj_t* lbl : {status_label_, notification_label_, chat_message_label_,
                              face_lock_label_, cam_btn_label_, emotion_badge_, low_battery_label_}) {
            if (lbl != nullptr) {
                lv_obj_set_style_text_font(lbl, tf, 0);
            }
        }
    }
    if (lvgl_theme->icon_font() != nullptr && lvgl_theme->icon_font()->font() != nullptr) {
        const lv_font_t* icf = lvgl_theme->icon_font()->font();
        for (lv_obj_t* lbl : {network_label_, mute_label_, battery_label_}) {
            if (lbl != nullptr) {
                lv_obj_set_style_text_font(lbl, icf, 0);
            }
        }
    }
}

void Tab5FaceDisplay::SetHideSubtitle(bool hide) {
    DisplayLockGuard lock(this);
    hide_subtitle_ = hide;
    if (bottom_bar_ == nullptr || chat_message_label_ == nullptr) {
        return;
    }
    if (hide) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    } else {
        const char* txt = lv_label_get_text(chat_message_label_);
        if (txt != nullptr && txt[0] != '\0') {
            lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
