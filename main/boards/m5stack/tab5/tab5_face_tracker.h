#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

class EspVideo;

struct Tab5FaceState {
    bool detected = false;
    bool detected_now = false;
    float cx = 0.5f;      // Normalized [0..1] horizontal position on landscape screen (0=left, 1=right)
    float cy = 0.5f;      // Normalized [0..1] vertical position on landscape screen (0=top, 1=bottom)
    float vx = 0.0f;      // Velocity in normalized units / second
    float vy = 0.0f;
    float box_x1 = 0.4f;  // Normalized [0..1] bounding box in 320x180 H2-mirrored preview space
    float box_y1 = 0.3f;
    float box_x2 = 0.6f;
    float box_y2 = 0.7f;
    float score = 0.0f;
    float ai_fps = 0.0f;
    uint32_t infer_ms = 0;
    uint32_t update_ms = 0;
};

class Tab5FaceTracker {
public:
    static constexpr int kFrameW = 320;
    static constexpr int kFrameH = 180;
    static constexpr size_t kFrameBytes = kFrameW * kFrameH * sizeof(uint16_t);

    Tab5FaceTracker() = default;
    ~Tab5FaceTracker();

    void Start(EspVideo* camera);
    Tab5FaceState GetState() const;

    void SetPreviewWanted(bool wanted) { preview_wanted_.store(wanted, std::memory_order_relaxed); }
    bool IsPreviewWanted() const { return preview_wanted_.load(std::memory_order_relaxed); }
    // 0 = no camera device, 1 = warming up, 2 = streaming frames, 3 = grab failed
    int GetCameraStatus() const { return cam_status_.load(std::memory_order_relaxed); }

    // Copies latest 320x180 H2-mirrored RGB565 frame and draws a face reticle overlay if available.
    bool CopyPreviewFrame(uint16_t* dst_rgb565, uint32_t* inout_seq) const;

private:
    static void TaskEntry(void* arg);
    void RunLoop();

    EspVideo* camera_ = nullptr;
    mutable std::mutex state_mutex_;
    Tab5FaceState state_{};

    mutable std::mutex preview_mutex_;
    uint16_t* work_buf_ = nullptr;
    uint16_t* preview_buf_ = nullptr;
    uint32_t preview_seq_ = 0;
    std::atomic<bool> preview_wanted_{false};
    std::atomic<bool> running_{false};
    std::atomic<int> cam_status_{1};
};
