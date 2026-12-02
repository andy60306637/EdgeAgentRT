#pragma once

// Video: a GStreamer pipeline whose frames are counted at the sink.
//   camera: nvarguscamerasrc sensor-id=N ! video/x-raw(memory:NVMM),WxH@F,NV12 ! fakesink
//   test:   videotestsrc is-live=true ! video/x-raw,WxH@F ! fakesink
// (The camera settings follow the setup proven on this board: IMX219 on CAM1/CSI-C, sensor-id 0,
// NV12 in NVMM, 1920x1080@30.) The frames stay in NVMM: the app only counts them, so it does not
// pay for a copy to system memory.

#include "simapp/config.hpp"
#include "simapp/faults.hpp"
#include "simapp/status.hpp"

#include <string>

typedef struct _GstElement GstElement;

namespace simapp {

class Video {
public:
    Video(const Config& config, Status& status, Faults& faults);
    ~Video();
    Video(const Video&) = delete;
    Video& operator=(const Video&) = delete;

    // Device stage: starts the pipeline for `source` (Camera or Test) and waits for the first
    // frame. On failure, `detail` holds the reason (the GStreamer error text when there is one).
    bool start(VideoSource source, std::string& detail, int64_t& firstFrameMs);
    VideoSource source() const { return source_; }

    // The video thread: bus messages, frame rate, recovery. Returns when Status::stop is set.
    void run(Beat& beat);
    void stop();

private:
    std::string describe() const;
    bool build(VideoSource source, std::string& detail);
    void teardown();
    std::string popError(int timeoutMs);

    const Config& config_;
    Status& status_;
    Faults& faults_;
    GstElement* pipeline_ = nullptr;
    VideoSource source_ = VideoSource::None;
};

}  // namespace simapp
