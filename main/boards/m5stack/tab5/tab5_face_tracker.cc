#pragma GCC optimize("O3")

#include "tab5_face_tracker.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "dl_detect_base.hpp"
#include "dl_detect_espdet_postprocessor.hpp"
#include "dl_image_preprocessor.hpp"
#include "dl_model_base.hpp"
#include "esp_video.h"
#include "tab5_face_model_data.h"

#define TAG "Tab5FaceTracker"

namespace {

class EspDetPicoFace {
public:
    EspDetPicoFace(float score_thr, float nms_thr, int internal_ram_bytes) {
        model_ = new dl::Model(reinterpret_cast<const char*>(TAB5_ESPDET_PICO_224_FACE_DATA),
                               fbs::MODEL_LOCATION_IN_FLASH_RODATA, internal_ram_bytes);
        model_->minimize();
        prep_ = new dl::image::ImagePreprocessor(model_, {0, 0, 0}, {255, 255, 255});
        // Preserve 16:9 aspect ratio inside 224x224 input so faces are never stretched vertically.
        prep_->enable_letterbox({114, 114, 114});
        post_ = new dl::detect::ESPDetPostProcessor(
            model_, prep_, score_thr, nms_thr, 8,
            {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}});
    }

    ~EspDetPicoFace() {
        delete post_;
        delete prep_;
        delete model_;
    }

    std::list<dl::detect::result_t>& Run(const dl::image::img_t& img) {
        post_->clear_result();
        prep_->preprocess(img);
        model_->run();
        post_->postprocess();
        post_->nms();
        return post_->get_result(img.width, img.height);
    }

private:
    dl::Model* model_ = nullptr;
    dl::image::ImagePreprocessor* prep_ = nullptr;
    dl::detect::ESPDetPostProcessor* post_ = nullptr;
};

static inline uint16_t MakeRgb565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void DrawHLine565(uint16_t* fb, int x0, int x1, int y, uint16_t col) {
    if (y < 0 || y >= Tab5FaceTracker::kFrameH) {
        return;
    }
    if (x0 > x1) {
        std::swap(x0, x1);
    }
    x0 = std::max(0, x0);
    x1 = std::min(Tab5FaceTracker::kFrameW - 1, x1);
    uint16_t* row = fb + y * Tab5FaceTracker::kFrameW;
    for (int x = x0; x <= x1; ++x) {
        row[x] = col;
    }
}

static void DrawVLine565(uint16_t* fb, int x, int y0, int y1, uint16_t col) {
    if (x < 0 || x >= Tab5FaceTracker::kFrameW) {
        return;
    }
    if (y0 > y1) {
        std::swap(y0, y1);
    }
    y0 = std::max(0, y0);
    y1 = std::min(Tab5FaceTracker::kFrameH - 1, y1);
    for (int y = y0; y <= y1; ++y) {
        fb[y * Tab5FaceTracker::kFrameW + x] = col;
    }
}

static void DrawReticle565(uint16_t* fb, int x1, int y1, int x2, int y2, uint16_t col) {
    x1 = std::clamp(x1, 1, Tab5FaceTracker::kFrameW - 2);
    x2 = std::clamp(x2, 1, Tab5FaceTracker::kFrameW - 2);
    y1 = std::clamp(y1, 1, Tab5FaceTracker::kFrameH - 2);
    y2 = std::clamp(y2, 1, Tab5FaceTracker::kFrameH - 2);
    if (x2 - x1 < 8 || y2 - y1 < 8) {
        return;
    }
    int corner = std::clamp(std::min(x2 - x1, y2 - y1) / 3, 6, 18);
    for (int t = 0; t < 2; ++t) {
        DrawHLine565(fb, x1, x1 + corner, y1 + t, col);
        DrawVLine565(fb, x1 + t, y1, y1 + corner, col);

        DrawHLine565(fb, x2 - corner, x2, y1 + t, col);
        DrawVLine565(fb, x2 - t, y1, y1 + corner, col);

        DrawHLine565(fb, x1, x1 + corner, y2 - t, col);
        DrawVLine565(fb, x1 + t, y2 - corner, y2, col);

        DrawHLine565(fb, x2 - corner, x2, y2 - t, col);
        DrawVLine565(fb, x2 - t, y2 - corner, y2, col);
    }
    int cx = (x1 + x2) / 2;
    int cy = (y1 + y2) / 2;
    DrawHLine565(fb, cx - 4, cx + 4, cy, col);
    DrawVLine565(fb, cx, cy - 4, cy + 4, col);
}

struct CandidateBox {
    float x1;
    float y1;
    float x2;
    float y2;
    float score;
};

}  // namespace

Tab5FaceTracker::~Tab5FaceTracker() {
    running_.store(false, std::memory_order_relaxed);
    vTaskDelay(pdMS_TO_TICKS(80));
    if (work_buf_ != nullptr) {
        heap_caps_free(work_buf_);
        work_buf_ = nullptr;
    }
    if (preview_buf_ != nullptr) {
        heap_caps_free(preview_buf_);
        preview_buf_ = nullptr;
    }
}

void Tab5FaceTracker::Start(EspVideo* camera) {
    if (camera == nullptr || running_.exchange(true)) {
        return;
    }
    camera_ = camera;

    work_buf_ = static_cast<uint16_t*>(
        heap_caps_aligned_calloc(64, kFrameBytes, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    preview_buf_ = static_cast<uint16_t*>(
        heap_caps_aligned_calloc(64, kFrameBytes, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (work_buf_ == nullptr || preview_buf_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate 320x180 PSRAM frame buffers");
        running_.store(false, std::memory_order_relaxed);
        return;
    }

    // Pin AI inference to Core 0 at low priority so Core 1 (LVGL + Audio loop) stays 100% fluid.
    xTaskCreatePinnedToCore(TaskEntry, "Tab5FaceAI", 8192, this, 2, nullptr, 0);
}

Tab5FaceState Tab5FaceTracker::GetState() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return state_;
}

bool Tab5FaceTracker::CopyPreviewFrame(uint16_t* dst_rgb565, uint32_t* inout_seq) const {
    if (dst_rgb565 == nullptr || preview_buf_ == nullptr) {
        return false;
    }
    Tab5FaceState snap;
    {
        std::lock_guard<std::mutex> lock(preview_mutex_);
        if (preview_seq_ == 0 || (inout_seq != nullptr && *inout_seq == preview_seq_)) {
            return false;
        }
        std::memcpy(dst_rgb565, preview_buf_, kFrameBytes);
        if (inout_seq != nullptr) {
            *inout_seq = preview_seq_;
        }
    }
    snap = GetState();
    if (snap.detected) {
        int x1 = static_cast<int>(snap.box_x1 * kFrameW);
        int y1 = static_cast<int>(snap.box_y1 * kFrameH);
        int x2 = static_cast<int>(snap.box_x2 * kFrameW);
        int y2 = static_cast<int>(snap.box_y2 * kFrameH);
        uint16_t col = snap.detected_now ? MakeRgb565(0, 255, 160) : MakeRgb565(255, 200, 40);
        DrawReticle565(dst_rgb565, x1, y1, x2, y2, col);
    }
    return true;
}

void Tab5FaceTracker::TaskEntry(void* arg) {
    static_cast<Tab5FaceTracker*>(arg)->RunLoop();
    vTaskDelete(nullptr);
}

void Tab5FaceTracker::RunLoop() {
    // Wait until ISP warmup finishes AND Audio/ESP-SR/Wi-Fi have claimed their internal DMA RAM.
    while (running_.load(std::memory_order_relaxed)) {
        if (camera_ == nullptr || !camera_->HasDevice()) {
            cam_status_.store(0, std::memory_order_relaxed);
        } else if (camera_->IsStreaming()) {
            cam_status_.store(2, std::memory_order_relaxed);
            break;
        } else {
            cam_status_.store(1, std::memory_order_relaxed);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    vTaskDelay(pdMS_TO_TICKS(600));

    size_t free_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    // Leave >160KB internal DMA SRAM free for ESP-SR AFE, esp-hosted SDIO Wi-Fi, and I2S DMA.
    int sram_budget = (free_internal > 230 * 1024) ? (64 * 1024) : 0;
    ESP_LOGI(TAG, "Starting ESPDet-Pico 224x224 face tracker (largest_free_internal=%u KB, budget=%d KB)",
             static_cast<unsigned>(free_internal / 1024), sram_budget / 1024);

    auto* detector = new EspDetPicoFace(0.22f, 0.40f, sram_budget);

    Tab5FaceState local{};
    int missed_frames = 99;
    uint32_t last_meas_ms = 0;
    uint32_t last_fps_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    int infer_count = 0;
    float current_fps = 0.0f;

    constexpr float kAcquireThr = 0.42f;
    constexpr float kHoldThr = 0.25f;

    while (running_.load(std::memory_order_relaxed)) {
        auto dev_state = Application::GetInstance().GetDeviceState();
        if (dev_state == kDeviceStateUpgrading) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        // Grab 320x180 RGB565 with hardware H2 horizontal selfie mirror (mirror_x=true at 0-deg).
        if (!camera_->GrabScaledRgb565(work_buf_, kFrameBytes, kFrameW, kFrameH, /*mirror_x=*/true)) {
            cam_status_.store(3, std::memory_order_relaxed);
            vTaskDelay(pdMS_TO_TICKS(35));
            continue;
        }
        cam_status_.store(2, std::memory_order_relaxed);

        dl::image::img_t img{};
        img.data = work_buf_;
        img.width = static_cast<uint16_t>(kFrameW);
        img.height = static_cast<uint16_t>(kFrameH);
        img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE;

        int64_t t0 = esp_timer_get_time();
        auto& results = detector->Run(img);
        uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        uint32_t infer_ms = static_cast<uint32_t>((esp_timer_get_time() - t0) / 1000);

        infer_count++;
        if (now_ms - last_fps_ms >= 1000) {
            current_fps = infer_count * 1000.0f / static_cast<float>(now_ms - last_fps_ms);
            infer_count = 0;
            last_fps_ms = now_ms;
        }

        float dt_pred = (last_meas_ms > 0)
                            ? std::clamp((now_ms - last_meas_ms) * 0.001f, 0.03f, 0.30f)
                            : 0.08f;
        float pred_cx = std::clamp(local.cx + local.vx * dt_pred, 0.0f, 1.0f);
        float pred_cy = std::clamp(local.cy + local.vy * dt_pred, 0.0f, 1.0f);

        CandidateBox cands[6];
        int n = 0;
        for (const auto& r : results) {
            if (n >= 6 || r.box.size() < 4) {
                break;
            }
            if (r.score < kHoldThr) {
                continue;
            }
            float x1 = std::clamp(r.box[0] / static_cast<float>(kFrameW), 0.0f, 1.0f);
            float y1 = std::clamp(r.box[1] / static_cast<float>(kFrameH), 0.0f, 1.0f);
            float x2 = std::clamp(r.box[2] / static_cast<float>(kFrameW), 0.0f, 1.0f);
            float y2 = std::clamp(r.box[3] / static_cast<float>(kFrameH), 0.0f, 1.0f);
            if ((x2 - x1) < 0.03f || (y2 - y1) < 0.04f) {
                continue;
            }
            cands[n++] = {x1, y1, x2, y2, r.score};
        }

        int best_idx = -1;
        float best_metric = -1e9f;
        for (int i = 0; i < n; ++i) {
            if (!local.detected && cands[i].score < kAcquireThr) {
                continue;
            }
            float cx = 0.5f * (cands[i].x1 + cands[i].x2);
            float cy = 0.5f * (cands[i].y1 + cands[i].y2);
            float area = (cands[i].x2 - cands[i].x1) * (cands[i].y2 - cands[i].y1);
            float metric = area * 2.2f + cands[i].score * 0.45f;
            if (local.detected) {
                float dist2 = (cx - pred_cx) * (cx - pred_cx) + (cy - pred_cy) * (cy - pred_cy);
                metric -= dist2 * 1.35f;
            }
            if (metric > best_metric) {
                best_metric = metric;
                best_idx = i;
            }
        }

        if (best_idx >= 0) {
            const auto& b = cands[best_idx];
            float meas_cx = 0.5f * (b.x1 + b.x2);
            float meas_cy = 0.5f * (b.y1 + b.y2);

            if (!local.detected) {
                local.cx = meas_cx;
                local.cy = meas_cy;
                local.vx = 0.0f;
                local.vy = 0.0f;
            } else {
                float rx = meas_cx - pred_cx;
                float ry = meas_cy - pred_cy;
                float dist = std::sqrt(rx * rx + ry * ry);
                // Deadzone suppression when stationary, fast Alpha-Beta tracking when moving.
                float alpha = (dist < 0.008f) ? 0.16f : ((dist > 0.06f) ? 0.68f : 0.46f);
                float beta = (dist < 0.008f) ? 0.02f : 0.16f;
                local.cx = std::clamp(pred_cx + alpha * rx, 0.0f, 1.0f);
                local.cy = std::clamp(pred_cy + alpha * ry, 0.0f, 1.0f);
                local.vx = std::clamp(local.vx * 0.82f + (beta / dt_pred) * rx, -1.6f, 1.6f);
                local.vy = std::clamp(local.vy * 0.82f + (beta / dt_pred) * ry, -1.2f, 1.2f);
            }

            local.box_x1 = b.x1;
            local.box_y1 = b.y1;
            local.box_x2 = b.x2;
            local.box_y2 = b.y2;
            local.score = b.score;
            local.detected = true;
            local.detected_now = true;
            missed_frames = 0;
            last_meas_ms = now_ms;
        } else {
            missed_frames++;
            local.detected_now = false;
            local.vx *= 0.72f;
            local.vy *= 0.72f;
            if (missed_frames >= 8) {
                local.detected = false;
            }
        }

        local.infer_ms = infer_ms;
        local.ai_fps = current_fps;
        local.update_ms = now_ms;

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_ = local;
        }

        {
            std::lock_guard<std::mutex> lock(preview_mutex_);
            std::swap(work_buf_, preview_buf_);
            preview_seq_++;
        }

        // Dynamic pacing: yield extra bus headroom while Opus TTS + AEC are streaming audio.
        uint32_t rest_ms = (dev_state == kDeviceStateSpeaking || dev_state == kDeviceStateConnecting)
                               ? 95
                               : 40;
        vTaskDelay(pdMS_TO_TICKS(rest_ms));
    }

    delete detector;
}
