// edgeagent-e4-workload: the primary workload of E4 (coexistence, plan §8.1).
//
// A fixed GStreamer pipeline (the camera as edgeagent-simapp opens it, or a test pattern), frames
// counted at the sink with their arrival times. Every --interval-s it writes one JSON line: frames,
// frame rate, the inter-frame interval's p50/p95/max in ms, and late frames (an interval above 1.5x
// the nominal period, i.e. at least one frame missing). A summary line at the end.
//
//   edgeagent-e4-workload [--source camera|test] [--mode capture|process] [--width 1920] [--height 1080]
//                         [--fps 30] [--seconds 600] [--interval-s 10] [--label TEXT]
//
// --mode capture (default): the frames stay in NVMM and go to a fakesink, exactly as
// edgeagent-simapp opens the camera. Only the camera path works; CPU and GPU stay almost idle.
// --mode process: an application that looks at its frames. nvvidconv copies each frame to system
// memory as GRAY8, a leaky 2-buffer queue drops frames when the analysis falls behind, and the
// sink's streaming thread runs a fixed CPU pass per frame (3x3 box blur, difference from the
// previous blurred frame, count of changed pixels: a simple motion detector). Frames are counted
// when that pass ends, so a frame the analysis could not keep up with shows as a late interval;
// the pass's own time is reported as proc_ms.
//
// Separate from edgeagent-simapp on purpose: changing the app's log or binary would change the
// baseline the C1/C2 evaluations learned. Not installed in the release image (evaluation only).

#include <gst/gst.h>
#include <time.h>

#include <algorithm>
#include <cstdint>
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
    std::vector<int64_t> proc;       // us per analysis pass (process mode)
    // Process mode only, touched by the streaming thread alone.
    int width = 0, height = 0;
    std::vector<uint8_t> blur, prev;
    uint64_t changed = 0;
};

void count(Frames* f, int64_t now, int64_t procUs) {
    std::lock_guard<std::mutex> lock(f->mu);
    if (f->last) f->intervals.push_back(now - f->last);
    f->last = now;
    f->arrivals.push_back(now);
    if (procUs >= 0) f->proc.push_back(procUs);
}

// The fixed analysis pass: 3x3 box blur of the luma plane, then the pixels that changed by more
// than 12 levels since the previous frame. The result is kept so the work cannot be optimised away.
void analyse(Frames* f, const uint8_t* y, size_t stride) {
    const int w = f->width, h = f->height;
    f->blur.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    for (int r = 1; r + 1 < h; ++r) {
        const uint8_t* a = y + static_cast<size_t>(r - 1) * stride;
        const uint8_t* b = a + stride;
        const uint8_t* c = b + stride;
        uint8_t* out = f->blur.data() + static_cast<size_t>(r) * static_cast<size_t>(w);
        for (int x = 1; x + 1 < w; ++x) {
            const unsigned sum = a[x - 1] + a[x] + a[x + 1] + b[x - 1] + b[x] + b[x + 1] + c[x - 1] + c[x] + c[x + 1];
            out[x] = static_cast<uint8_t>(sum / 9);
        }
    }
    if (f->prev.size() == f->blur.size()) {
        uint64_t n = 0;
        for (size_t i = 0; i < f->blur.size(); ++i) n += std::abs(int(f->blur[i]) - int(f->prev[i])) > 12;
        f->changed += n;
    }
    f->prev.swap(f->blur);
}

void onHandoff(GstElement*, GstBuffer* buf, GstPad*, gpointer data) {
    auto* f = static_cast<Frames*>(data);
    const int64_t t0 = monoUs();
    GstMapInfo map;
    if (!gst_buffer_map(buf, &map, GST_MAP_READ)) return;
    const size_t need = static_cast<size_t>(f->width) * static_cast<size_t>(f->height);
    if (map.size >= need) {
        // nvvidconv may pad rows; the plane is the first height rows of the buffer.
        const size_t stride = map.size % static_cast<size_t>(f->height) == 0 ? map.size / static_cast<size_t>(f->height)
                                                                              : static_cast<size_t>(f->width);
        analyse(f, map.data, std::max(stride, static_cast<size_t>(f->width)));
    }
    gst_buffer_unmap(buf, &map);
    const int64_t now = monoUs();
    count(f, now, now - t0);
}

GstPadProbeReturn onFrame(GstPad*, GstPadProbeInfo*, gpointer data) {
    count(static_cast<Frames*>(data), monoUs(), -1);
    return GST_PAD_PROBE_OK;
}

double pct(std::vector<int64_t> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
    return static_cast<double>(v[i]) / 1000.0;
}

void line(const char* kind, const std::string& label, double t, size_t frames, double secs,
          const std::vector<int64_t>& iv, int64_t periodUs, const std::vector<int64_t>* proc) {
    size_t late = 0;
    for (int64_t x : iv) late += x > periodUs * 3 / 2;
    const int64_t mx = iv.empty() ? 0 : *std::max_element(iv.begin(), iv.end());
    std::printf("{\"kind\":\"%s\",\"label\":\"%s\",\"t_s\":%.1f,\"frames\":%zu,\"fps\":%.2f,\"interval_ms\":{\"p50\":%.2f,"
                "\"p95\":%.2f,\"max\":%.2f},\"late\":%zu",
                kind, label.c_str(), t, frames, secs > 0 ? static_cast<double>(frames) / secs : 0.0, pct(iv, 0.5),
                pct(iv, 0.95), static_cast<double>(mx) / 1000.0, late);
    if (proc) std::printf(",\"proc_ms\":{\"p50\":%.2f,\"p95\":%.2f}", pct(*proc, 0.5), pct(*proc, 0.95));
    std::printf("}\n");
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    std::string source = "test", mode = "capture", label;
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
        else if (a == "--mode") mode = v;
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
    if ((source != "camera" && source != "test") || (mode != "capture" && mode != "process") || fps <= 0 ||
        width < 3 || height < 3) {
        std::fprintf(stderr, "edgeagent-e4-workload: --source camera|test, --mode capture|process, size and fps\n");
        return 2;
    }
    gst_init(&argc, &argv);
    const bool process = mode == "process";
    // process: frames to system memory as GRAY8, a leaky queue, the analysis in the sink's thread.
    const char* tail = process ? "queue max-size-buffers=2 max-size-bytes=0 max-size-time=0 leaky=downstream ! "
                                 "fakesink name=sink sync=false signal-handoffs=true"
                               : "fakesink name=sink sync=false";
    char desc[768];
    if (source == "camera")
        std::snprintf(desc, sizeof desc,
                      "nvarguscamerasrc sensor-id=0 ! video/x-raw(memory:NVMM),width=%d,height=%d,framerate=%d/1,format=NV12 ! "
                      "%s%s",
                      width, height, fps, process ? "nvvidconv ! video/x-raw,format=GRAY8 ! " : "", tail);
    else
        std::snprintf(desc, sizeof desc,
                      "videotestsrc is-live=true pattern=%s ! video/x-raw,width=%d,height=%d,framerate=%d/1%s ! %s",
                      process ? "ball" : "smpte", width, height, fps, process ? ",format=GRAY8" : "", tail);
    GError* err = nullptr;
    GstElement* pipe = gst_parse_launch(desc, &err);
    if (!pipe) {
        std::fprintf(stderr, "edgeagent-e4-workload: %s\n", err ? err->message : "cannot build the pipeline");
        return 1;
    }
    Frames frames;
    frames.width = width;
    frames.height = height;
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
    GstPad* pad = sink ? gst_element_get_static_pad(sink, "sink") : nullptr;
    if (!pad) {
        std::fprintf(stderr, "edgeagent-e4-workload: no sink pad\n");
        return 1;
    }
    if (process)
        g_signal_connect(sink, "handoff", G_CALLBACK(onHandoff), &frames);
    else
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
    std::vector<int64_t> all, allProc;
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
            std::vector<int64_t> iv, pr;
            size_t n;
            {
                std::lock_guard<std::mutex> lock(frames.mu);
                iv.swap(frames.intervals);
                pr.swap(frames.proc);
                n = frames.arrivals.size();
                frames.arrivals.clear();
            }
            totalFrames += n;
            all.insert(all.end(), iv.begin(), iv.end());
            allProc.insert(allProc.end(), pr.begin(), pr.end());
            line("window", label, static_cast<double>(monoUs() - t0) / 1e6, n, intervalS, iv, periodUs,
                 process ? &pr : nullptr);
            next += static_cast<int64_t>(intervalS) * 1000000;
        }
    }
    gst_element_set_state(pipe, GST_STATE_NULL);
    {
        std::lock_guard<std::mutex> lock(frames.mu);
        totalFrames += frames.arrivals.size();
        all.insert(all.end(), frames.intervals.begin(), frames.intervals.end());
        allProc.insert(allProc.end(), frames.proc.begin(), frames.proc.end());
    }
    line("summary", label, static_cast<double>(monoUs() - t0) / 1e6, totalFrames,
         static_cast<double>(monoUs() - t0) / 1e6, all, periodUs, process ? &allProc : nullptr);
    if (process) std::fprintf(stderr, "edgeagent-e4-workload: changed pixels %llu\n", (unsigned long long)frames.changed);
    gst_object_unref(bus);
    gst_object_unref(pipe);
    return rc;
}
