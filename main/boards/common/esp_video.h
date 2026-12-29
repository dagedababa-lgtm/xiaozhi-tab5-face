#pragma once
#include "sdkconfig.h"

#include <lvgl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "camera.h"
#include "esp_video_init.h"
#include "jpg/image_to_jpeg.h"

struct JpegChunk {
    uint8_t* data;
    size_t len;
};

class EspVideo : public Camera {
public:
    struct Orientation {
        bool hmirror;
        bool vflip;
    };
    using SensorOrientationCallback = std::optional<Orientation> (*)(uint16_t sensor_pid);

private:
    void ConfigureOrientation(SensorOrientationCallback callback);

    struct FrameBuffer {
        uint8_t* data = nullptr;
        size_t len = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        v4l2_pix_fmt_t format = 0;
    } frame_;
    v4l2_pix_fmt_t sensor_format_ = 0;
    uint16_t sensor_width_ = 0;
    uint16_t sensor_height_ = 0;
    int video_fd_ = -1;
    bool streaming_on_ = false;
    mutable std::mutex v4l2_mutex_;
    void* scale_ppa_client_ = nullptr;
    struct MmapBuffer {
        void* start = nullptr;
        size_t length = 0;
    };
    std::vector<MmapBuffer> mmap_buffers_;
    std::string explain_url_;
    std::string explain_token_;
    std::thread encoder_thread_;

public:
    // Board defaults are applied before streaming; explicit mirror configuration takes precedence.
    EspVideo(const esp_video_init_config_t& config,
             SensorOrientationCallback orientation_callback = nullptr);
    ~EspVideo() override;

    virtual void SetExplainUrl(const std::string& url, const std::string& token);
    virtual bool Capture();
    bool HasDevice() const { return video_fd_ >= 0; }
    bool IsStreaming() const { return streaming_on_ && video_fd_ >= 0; }
    uint32_t sensor_format() const { return sensor_format_; }
    uint16_t sensor_width() const { return sensor_width_; }
    uint16_t sensor_height() const { return sensor_height_; }
    // Thread-safe non-blocking downscaled RGB565 frame grab via ESP32-P4 PPA SRM for face tracking / PiP.
    bool GrabScaledRgb565(uint16_t* dst, size_t dst_bytes, uint16_t dst_w, uint16_t dst_h,
                          bool mirror_x = false);
    // 翻转控制函数
    virtual bool SetHMirror(bool enabled) override;
    virtual bool SetVFlip(bool enabled) override;
    virtual std::expected<std::string, std::string> Explain(const std::string& question) override;
    std::expected<std::string, std::string> Explain(const std::string& question,
                                                    const std::string& url,
                                                    const std::string& token) override;
};
