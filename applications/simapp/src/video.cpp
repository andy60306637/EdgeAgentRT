#include "simapp/video.hpp"

#include "simapp/log.hpp"

#include <gst/gst.h>

#include <cstdio>
#include <thread>

namespace simapp {

namespace {

GstPadProbeReturn countFrame(GstPad*, GstPadProbeInfo*, gpointer data) {
    static_cast<Status*>(data)->frames.fetch_add(1);
    return GST_PAD_PROBE_OK;
}

std::string fmt1(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}

}  // namespace

Video::Video(const Config& config, Status& status, Faults& faults) : config_(config), status_(status), faults_(faults) {}

Video::~Video() { teardown(); }

std::string Video::describe() const {
    if (source_ == VideoSource::Camera)
        return "camera sensor-id=" + std::to_string(config_.sensorId) + " " + std::to_string(config_.width) + "x" +
               std::to_string(config_.height) + "@" + std::to_string(config_.fps);
    return "test pattern " + std::to_string(config_.testWidth) + "x" + std::to_string(config_.testHeight) + "@" +
           std::to_string(config_.fps);
}

bool Video::build(VideoSource source, std::string& detail) {
    char desc[512];
    if (source == VideoSource::Camera) {
        std::snprintf(desc, sizeof desc,
                      "nvarguscamerasrc sensor-id=%d ! "
                      "video/x-raw(memory:NVMM),width=%d,height=%d,framerate=%d/1,format=NV12 ! "
                      "fakesink name=sink sync=false",
                      config_.sensorId, config_.width, config_.height, config_.fps);
    } else {
        std::snprintf(desc, sizeof desc,
                      "videotestsrc is-live=true pattern=smpte ! "
                      "video/x-raw,width=%d,height=%d,framerate=%d/1 ! fakesink name=sink sync=false",
                      config_.testWidth, config_.testHeight, config_.fps);
    }
    GError* err = nullptr;
    pipeline_ = gst_parse_launch(desc, &err);
    if (err) {
        detail = err->message;
        g_error_free(err);
        teardown();
        return false;
    }
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline_), "sink");
    GstPad* pad = sink ? gst_element_get_static_pad(sink, "sink") : nullptr;
    if (!pad) {
        detail = "pipeline has no sink pad";
        if (sink) gst_object_unref(sink);
        teardown();
        return false;
    }
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, countFrame, &status_, nullptr);
    gst_object_unref(pad);
    gst_object_unref(sink);
    source_ = source;
    return true;
}

void Video::teardown() {
    if (!pipeline_) return;
    gst_element_set_state(pipeline_, GST_STATE_NULL);
    gst_object_unref(pipeline_);
    pipeline_ = nullptr;
    status_.videoRunning.store(false);
}

std::string Video::popError(int timeoutMs) {
    if (!pipeline_) return "";
    GstBus* bus = gst_element_get_bus(pipeline_);
    GstMessage* msg = gst_bus_timed_pop_filtered(bus, static_cast<GstClockTime>(timeoutMs) * GST_MSECOND,
                                                 static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS));
    gst_object_unref(bus);
    if (!msg) return "";
    std::string text;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError* err = nullptr;
        gchar* dbg = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        text = std::string(GST_OBJECT_NAME(msg->src)) + ": " + (err ? err->message : "unknown error");
        if (err) g_error_free(err);
        g_free(dbg);
    } else {
        text = "end of stream";
    }
    gst_message_unref(msg);
    return text;
}

bool Video::start(VideoSource source, std::string& detail, int64_t& firstFrameMs) {
    teardown();
    if (!build(source, detail)) return false;
    const int64_t t0 = monoMs();
    const uint64_t before = status_.frames.load();
    if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        detail = popError(500);
        if (detail.empty()) detail = "pipeline refused to start";
        teardown();
        return false;
    }
    while (monoMs() - t0 < config_.firstFrameTimeoutMs && !status_.stop.load()) {
        const std::string err = popError(100);
        if (!err.empty()) {
            detail = err;
            teardown();
            return false;
        }
        if (status_.frames.load() > before) {
            firstFrameMs = monoMs() - t0;
            status_.targetFps.store(config_.fps);
            status_.videoRunning.store(true);
            return true;
        }
    }
    detail = "no frame within " + std::to_string(config_.firstFrameTimeoutMs) + " ms";
    teardown();
    return false;
}

void Video::run(Beat& beat) {
    logs::nameThread("video");
    const auto log = logs::get("simapp.video");
    beat.start();
    logs::info(log, "V100", "pipeline running: " + describe());

    uint64_t lastFrames = status_.frames.load();
    int64_t lastMs = monoMs();
    int lowSeconds = 0;
    bool lowReported = false;
    int64_t restartAtMs = 0;
    bool hung = false;

    while (!status_.stop.load()) {
        if (faults_.hangDue("video")) {
            hung = true;  // stop ticking: the health thread will report this thread as stalled
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        if (!hung) beat.tick();

        if (!pipeline_) {
            if (restartAtMs && monoMs() >= restartAtMs) {
                std::string detail;
                int64_t first = 0;
                logs::info(log, "V171", "restarting pipeline: " + describe());
                if (start(source_, detail, first)) {
                    logs::info(log, "V100", "pipeline running: " + describe() + " (first frame after " +
                                                std::to_string(first) + " ms)");
                    lastFrames = status_.frames.load();
                    lastMs = monoMs();
                    restartAtMs = 0;
                } else {
                    logs::error(log, "V172", "restart failed: " + detail);
                    restartAtMs = monoMs() + 5000;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        const std::string err = popError(200);
        if (!err.empty()) {
            logs::error(log, "V170", "pipeline error: " + err);
            teardown();
            restartAtMs = monoMs() + 5000;
            continue;
        }

        const int64_t now = monoMs();
        if (now - lastMs >= 1000) {
            const uint64_t f = status_.frames.load();
            const double fps = static_cast<double>(f - lastFrames) * 1000.0 / static_cast<double>(now - lastMs);
            status_.fpsX10.store(static_cast<int>(fps * 10.0 + 0.5));
            lastFrames = f;
            lastMs = now;
            if (fps < 0.8 * config_.fps) {
                if (++lowSeconds >= 3 && !lowReported) {
                    logs::warn(log, "V160", "frame rate low: " + fmt1(fps) + " fps, target " + std::to_string(config_.fps));
                    lowReported = true;
                }
            } else {
                if (lowReported) logs::info(log, "V161", "frame rate recovered: " + fmt1(fps) + " fps");
                lowSeconds = 0;
                lowReported = false;
            }
        }
    }
    teardown();
    beat.finish();
}

void Video::stop() { status_.stop.store(true); }

}  // namespace simapp
