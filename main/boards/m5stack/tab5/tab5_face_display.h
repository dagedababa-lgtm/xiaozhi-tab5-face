#pragma once

#include "display/lcd_display.h"
#include "tab5_face_tracker.h"

#include <cstdint>
#include <memory>
#include <string>

class Tab5FaceDisplay : public LcdDisplay {
public:
    static constexpr int kScreenW = 1280;
    static constexpr int kScreenH = 720;
    static constexpr int kNativePanelW = 720;
    static constexpr int kNativePanelH = 1280;
    static constexpr int kMouthW = 300;
    static constexpr int kMouthH = 116;

    Tab5FaceDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                    Tab5FaceTracker* tracker);
    ~Tab5FaceDisplay() override;

    void SetupUI() override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;
    void SetTheme(Theme* theme) override;
    void SetHideSubtitle(bool hide) override;

private:
    enum class EmotionPreset : uint8_t {
        kNeutral = 0,
        kHappy,
        kLaughing,
        kFunny,
        kSad,
        kAngry,
        kCrying,
        kLoving,
        kEmbarrassed,
        kSurprised,
        kShocked,
        kThinking,
        kWinking,
        kCool,
        kRelaxed,
        kDelicious,
        kKissy,
        kConfident,
        kSleepy,
        kSilly,
        kConfused,
    };

    struct EyeWidgets {
        lv_obj_t* aura = nullptr;
        lv_obj_t* socket = nullptr;
        lv_obj_t* iris = nullptr;
        lv_obj_t* pupil = nullptr;
        lv_obj_t* spec_main = nullptr;
        lv_obj_t* spec_sub = nullptr;
        lv_obj_t* upper_lid = nullptr;
        lv_obj_t* lower_lid = nullptr;
        lv_obj_t* brow = nullptr;
    };

    struct FaceTargetStyle {
        uint32_t primary_hex = 0x00E5FF;
        uint32_t pupil_hex = 0x072338;
        float eye_scale_h = 1.0f;
        float pupil_scale = 1.0f;
        float upper_lid_l = 0.0f;   // 0..1 coverage from top
        float upper_lid_r = 0.0f;
        float lower_lid_l = 0.0f;   // 0..1 coverage from bottom (happy crescent)
        float lower_lid_r = 0.0f;
        int16_t brow_deg10_l = 0;   // 0.1 deg units (+ = angry inward tilt on left eye)
        int16_t brow_deg10_r = 0;   // 0.1 deg units (- = angry inward tilt on right eye)
        int16_t brow_show = 0;      // 0 or 1
        float blush_opa = 0.0f;     // 0..1
        bool show_tears = false;
        float mouth_curve = 0.22f;  // -1 (frown) .. +1 (big smile)
        float mouth_base_open = 0.0f;
        float mouth_width = 1.0f;
        uint8_t mouth_shape = 0;    // 0=arc/talk, 1=open-D, 2=round-O, 3=kiss-o, 4=cat-W, 5=wavy-angry
        const char* badge_text = "";
    };

    static void AnimTimerCb(lv_timer_t* timer);
    static void OnFaceTapCb(lv_event_t* e);
    static void OnCamToggleCb(lv_event_t* e);

    void TickAnimation();
    void CreateEye(lv_obj_t* parent, EyeWidgets& eye, int center_x, int center_y);
    FaceTargetStyle StyleForPreset(EmotionPreset preset) const;
    void RenderMouthCanvas(float open_amt, float curve, float width_scale, uint8_t shape,
                           uint32_t color_hex, float phase);
    void TogglePipPreview();

    Tab5FaceTracker* tracker_ = nullptr;
    lv_timer_t* anim_timer_ = nullptr;

    // UI widgets
    lv_obj_t* face_stage_ = nullptr;
    lv_obj_t* ambient_glow_ = nullptr;
    EyeWidgets left_eye_{};
    EyeWidgets right_eye_{};
    lv_obj_t* left_cheek_ = nullptr;
    lv_obj_t* right_cheek_ = nullptr;
    lv_obj_t* left_tear_ = nullptr;
    lv_obj_t* right_tear_ = nullptr;
    lv_obj_t* emotion_badge_ = nullptr;

    lv_obj_t* mouth_img_ = nullptr;
    uint16_t* mouth_buf_ = nullptr;
    lv_image_dsc_t mouth_dsc_{};

    lv_obj_t* face_lock_pill_ = nullptr;
    lv_obj_t* face_lock_dot_ = nullptr;
    lv_obj_t* face_lock_label_ = nullptr;
    lv_obj_t* cam_btn_ = nullptr;
    lv_obj_t* cam_btn_label_ = nullptr;
    lv_obj_t* role_tag_label_ = nullptr;

    lv_obj_t* pip_card_ = nullptr;
    lv_obj_t* pip_img_ = nullptr;
    lv_obj_t* pip_info_label_ = nullptr;
    uint16_t* pip_buf_ = nullptr;
    lv_image_dsc_t pip_dsc_{};
    uint32_t pip_last_seq_ = 0;
    bool pip_visible_ = false;

    // Animation state
    EmotionPreset preset_ = EmotionPreset::kNeutral;
    std::string emotion_name_ = "neutral";
    float cur_gaze_x_ = 0.0f;   // [-1..+1]
    float cur_gaze_y_ = 0.0f;   // [-1..+1]
    float cur_upper_l_ = 0.0f;
    float cur_upper_r_ = 0.0f;
    float cur_lower_l_ = 0.0f;
    float cur_lower_r_ = 0.0f;
    float cur_eye_scale_h_ = 1.0f;
    float cur_pupil_scale_ = 1.0f;
    float cur_mouth_open_ = 0.0f;
    float cur_mouth_curve_ = 0.22f;
    float cur_mouth_width_ = 1.0f;
    float cur_blush_ = 0.0f;

    // Natural blink & idle saccade state
    uint32_t next_blink_ms_ = 2500;
    uint32_t blink_start_ms_ = 0;
    bool blinking_ = false;
    bool double_blink_pending_ = false;
    uint32_t next_idle_saccade_ms_ = 1800;
    float idle_target_x_ = 0.0f;
    float idle_target_y_ = 0.0f;
    bool last_face_locked_ = false;
    uint32_t last_applied_color_ = 0;

    // Cached mouth draw signature to skip redundant pixel fills when completely still
    int last_mouth_sig_ = -1;
};
