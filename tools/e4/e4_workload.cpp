// edgeagent-e4-workload: the primary workload of E4 (coexistence, plan §8.1).
//
// A fixed GStreamer pipeline (the camera as edgeagent-simapp opens it, or a test pattern), frames
// counted at the sink with their arrival times. Every --interval-s it writes one JSON line: frames,
// frame rate, the inter-frame interval's p50/p95/max in ms, and late frames (an interval above 1.5x
// the nominal period, i.e. at least one frame missing). A summary line at the end.
//
//   edgeagent-e4-workload [--source camera|test] [--width 1920] [--height 1080] [--fps 30]
//                         [--seconds 600] [--interval-s 10] [--label TEXT]
//
// Separate from edgeagent-simapp on purpose: changing the app's log or binary would change the
// baseline the C1/C2 evaluations learned. Not installed in the release image (evaluation only).

#include <gst/gst.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

int64_t monoUs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

struct Frames {
    std::mutex mu;
    std::vector<int64_t> arrivals;  // monotonic us, since the last report
    int64_t last = 0;
    std::vector<int64_t> intervals;  // us
};

GstPadProbeReturn onFrame(GstPad*, GstPadProbeInfo*, gpointer data) {
    auto* f = static_cast<Frames*>(data);
    const int64_t now = monoUs();
    std::lock_guard<std::mutex> lock(f->mu);
    if (f->last) f->intervals.push_back(now - f->last);
    f->last = now;
    f->arrivals.push_back(now);
    return GST_PAD_PROBE_OK;
}

double pct(std::vector<int64_t> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
    return static_cast<double>(v[i]) / 1000.0;
}

void line(const char* kind, const std::string& label, double t, size_t frames, double secs,
          const std::vector<int64_t>& iv, int64_t periodUs) {
    size_t late = 0;
    for (int64_t x : iv) late += x > periodUs * 3 / 2;
    const int64_t mx = iv.empty() ? 0 : *std::max_element(iv.begin(), iv.end());
    std::printf("{\"kind\":\"%s\",\"label\":\"%s\",\"t_s\":%.1f,\"frames\":%zu,\"fps\":%.2f,\"interval_ms\":{\"p50\":%.2f,"
                "\"p95\":%.2f,\"max\":%.2f},\"late\":%zu}\n",
                kind, label.c_str(), t, frames, secs > 0 ? static_cast<double>(frames) / secs : 0.0, pct(iv, 0.5),
                pct(iv, 0.95), static_cast<double>(mx) / 1000.0, late);
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    std::string source = "test", label;
    int width = 1920, height = 1080, fps = 30, seconds = 600, intervalS = 10;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (!v) {
            std::fprintf(stderr, "edgeagent-e4-workload: %s needs a value\n", a.c_str());
            return 2;
        }
        ++i;
        if (a == "--source") source = v;
        else if (a == "--width") width = std::atoi(v);
        else if (a == "--height") height = std::atoi(v);
        else if (a == "--fps") fps = std::atoi(v);
        else if (a == "--seconds") seconds = std::atoi(v);
        else if (a == "--interval-s") intervalS = std::max(1, std::atoi(v));
        else if (a == "--label") label = v;
        else {
            std::fprintf(stderr, "edgeagent-e4-workload: unknown option %s\n", a.c_str());
            return 2;
        }
    }
    if ((source != "camera" && source != "test") || fps <= 0 || width <= 0 || height <= 0) {
        std::fprintf(stderr, "edgeagent-e4-workload: --source camera|test, positive size and fps\n");
        return 2;
    }
    gst_init(&argc, &argv);
    char desc[512];
    if (source == "camera")
        std::snprintf(desc, sizeof desc,
                      "nvarguscamerasrc sensor-id=0 ! video/x-raw(memory:NVMM),width=%d,height=%d,framerate=%d/1,format=NV12 ! "
                      "fakesink name=sink sync=false",
                      width, height, fps);
    else
        std::snprintf(desc, sizeof desc,
                      "videotestsrc is-live=true pattern=smpte ! video/x-raw,width=%d,height=%d,framerate=%d/1 ! "
                      "fakesink name=sink sync=false",
                      width, height, fps);
    GError* err = nullptr;
    GstElement* pipe = gst_parse_launch(desc, &err);
    if (!pipe) {
        std::fprintf(stderr, "edgeagent-e4-workload: %s\n", err ? err->message : "cannot build the pipeline");
        return 1;
    }
    Frames frames;
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
    GstPad* pad = sink ? gst_element_get_static_pad(sink, "sink") : nullptr;
    if (!pad) {
        std::fprintf(stderr, "edgeagent-e4-workload: no sink pad\n");
        return 1;
    }
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, onFrame, &frames, nullptr);
    gst_object_unref(pad);
    gst_object_unref(sink);
    if (gst_element_set_state(pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        std::fprintf(stderr, "edgeagent-e4-workload: the pipeline does not start\n");
        return 1;
    }
    const int64_t periodUs = 1000000 / fps;
    const int64_t t0 = monoUs();
    int64_t next = t0 + static_cast<int64_t>(intervalS) * 1000000;
    size_t totalFrames = 0;
    std::vector<int64_t> all;
    GstBus* bus = gst_element_get_bus(pipe);
    int rc = 0;
    while (monoUs() - t0 < static_cast<int64_t>(seconds) * 1000000) {
        GstMessage* m = gst_bus_timed_pop_filtered(bus, 200 * GST_MSECOND,
                                                   static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS));
        if (m) {
            if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_ERROR) {
                GError* e = nullptr;
                gst_message_parse_error(m, &e, nullptr);
                std::fprintf(stderr, "edgeagent-e4-workload: %s\n", e ? e->message : "pipeline error");
                if (e) g_error_free(e);
                rc = 1;
            }
            gst_message_unref(m);
            break;
        }
        if (monoUs() >= next) {
            std::vector<int64_t> iv;
            size_t n;
            {
                std::lock_guard<std::mutex> lock(frames.mu);
                iv.swap(frames.intervals);
                n = frames.arrivals.size();
                frames.arrivals.clear();
            }
            totalFrames += n;
            all.insert(all.end(), iv.begin(), iv.end());
            line("window", label, static_cast<double>(monoUs() - t0) / 1e6, n, intervalS, iv, periodUs);
            next += static_cast<int64_t>(intervalS) * 1000000;
        }
    }
    gst_element_set_state(pipe, GST_STATE_NULL);
    {
        std::lock_guard<std::mutex> lock(frames.mu);
        totalFrames += frames.arrivals.size();
        all.insert(all.end(), frames.intervals.begin(), frames.intervals.end());
    }
    line("summary", label, static_cast<double>(monoUs() - t0) / 1e6, totalFrames,
         static_cast<double>(monoUs() - t0) / 1e6, all, periodUs);
    gst_object_unref(bus);
    gst_object_unref(pipe);
    return rc;
}
