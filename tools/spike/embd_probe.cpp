// embd_probe: S0 spike of the telemetry encoder (TODO/idea-telemetry-tokens.md, §5 S0): can the
// board's llama.cpp take embedding rows instead of tokens (llama_batch_ext_add_embd), and what does
// it cost? Not part of the product; built by tools/spike/build-embd-probe.sh against the image's
// libllama.
//
//   embd_probe MODEL.gguf [--json OUT] [--ngl N] [--verbose]
//
// 1. Equivalence. One prompt is decoded three ways: as tokens; as the same tokens' input
//    embeddings (rows of token_embd.weight read from the GGUF and dequantized), every position;
//    and as text + embeddings + text. The logits of the last position must agree with the token
//    path (same argmax and top-5, small max |diff|, cosine ~ 1), and greedy continuations too.
//    A control decodes the mixed path's three batches as tokens: splitting a prompt into batches
//    changes the arithmetic by itself, so the mixed path is compared with it as well.
// 2. Cost. K soft tokens (K = 16, 32, 64, 128: random vectors with the mean norm of real token
//    rows) between a text prefix and a suffix: the time of the embedding batch next to the same
//    number of text tokens, of the suffix, and of 32 greedy tokens; VmRSS and MemAvailable.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "ggml.h"
#include "gguf.h"
#include "llama.h"

namespace {

bool gVerbose = false;

void logCb(ggml_log_level level, const char* text, void*) {
    if (gVerbose || level >= GGML_LOG_LEVEL_WARN) std::fputs(text, stderr);
}

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

long procKb(const char* file, const char* key) {
    std::ifstream in(file);
    std::string line;
    const size_t n = std::strlen(key);
    while (std::getline(in, line)) {
        if (line.compare(0, n, key) == 0) return std::strtol(line.c_str() + n, nullptr, 10);
    }
    return -1;
}
long rssKb() { return procKb("/proc/self/status", "VmRSS:"); }
long hwmKb() { return procKb("/proc/self/status", "VmHWM:"); }
long availKb() { return procKb("/proc/meminfo", "MemAvailable:"); }

// Rows of token_embd.weight, read from the file and dequantized (the model itself keeps the
// tensor on the GPU; nothing in the llama API hands out input embeddings).
struct TokenRows {
    FILE* f = nullptr;
    size_t base = 0;
    ggml_type type = GGML_TYPE_F32;
    size_t rowBytes = 0;
    int nEmbd = 0;
    int nVocab = 0;
    std::vector<uint8_t> buf;

    bool open(const char* path, int nEmbd_, std::string& err) {
        gguf_init_params gp{true, nullptr};
        gguf_context* g = gguf_init_from_file(path, gp);
        if (!g) return err = "gguf_init_from_file failed", false;
        const int64_t ti = gguf_find_tensor(g, "token_embd.weight");
        if (ti < 0) {
            gguf_free(g);
            return err = "no token_embd.weight", false;
        }
        nEmbd = nEmbd_;
        type = gguf_get_tensor_type(g, ti);
        rowBytes = ggml_row_size(type, nEmbd);
        const size_t total = gguf_get_tensor_size(g, ti);
        base = gguf_get_data_offset(g) + gguf_get_tensor_offset(g, ti);
        gguf_free(g);
        if (total % rowBytes) return err = "token_embd.weight size is not a whole number of rows", false;
        nVocab = static_cast<int>(total / rowBytes);
        if (!ggml_get_type_traits(type)->to_float) return err = std::string("no to_float for ") + ggml_type_name(type), false;
        f = std::fopen(path, "rb");
        if (!f) return err = "cannot open the model file", false;
        buf.resize(rowBytes);
        return true;
    }
    void row(llama_token t, float* out) {
        if (fseeko(f, static_cast<off_t>(base + static_cast<size_t>(t) * rowBytes), SEEK_SET) != 0 ||
            std::fread(buf.data(), 1, rowBytes, f) != rowBytes) {
            std::fprintf(stderr, "embd_probe: reading row %d failed\n", t);
            std::exit(1);
        }
        ggml_get_type_traits(type)->to_float(buf.data(), out, nEmbd);
    }
};

struct Probe {
    llama_model* model = nullptr;
    llama_context* ctx = nullptr;
    const llama_vocab* vocab = nullptr;
    llama_batch_ext* batch = nullptr;
    int nEmbd = 0;
    int nVocab = 0;
    int pos = 0;

    void reset() {
        llama_memory_clear(llama_get_memory(ctx), true);
        pos = 0;
    }
    std::vector<llama_token> tokenize(const std::string& s) {
        std::vector<llama_token> t(s.size() + 16);
        const int n = llama_tokenize(vocab, s.c_str(), static_cast<int32_t>(s.size()), t.data(),
                                     static_cast<int32_t>(t.size()), false, true);
        if (n < 0) {
            std::fprintf(stderr, "embd_probe: tokenize failed\n");
            std::exit(1);
        }
        t.resize(n);
        return t;
    }
    std::string piece(llama_token t) {
        char b[256];
        const int n = llama_token_to_piece(vocab, t, b, sizeof b, 0, false);
        return n > 0 ? std::string(b, n) : std::string();
    }
    // llama_process may return before the backend has finished; the timings wait for it.
    void process(const char* what) {
        const int32_t r = llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
        if (r != 0) {
            std::fprintf(stderr, "embd_probe: llama_process (%s) returned %d\n", what, r);
            std::exit(1);
        }
        llama_synchronize(ctx);
    }
    // Decodes tokens; with wantLogits, the last one's logits are kept.
    void tokens(const std::vector<llama_token>& toks, bool wantLogits) {
        llama_batch_ext_clear(batch);
        int32_t idx = -1;
        for (llama_token t : toks) {
            idx = llama_batch_ext_add_token(batch, 0, t);
            if (idx < 0) {
                std::fprintf(stderr, "embd_probe: add_token returned %d\n", idx);
                std::exit(1);
            }
            const llama_pos p = pos++;
            llama_batch_ext_set_pos(batch, idx, &p);
        }
        if (wantLogits && idx >= 0) llama_batch_ext_set_output_logits(batch, idx, true);
        process("tokens");
    }
    // Decodes n embedding rows (n x nEmbd floats), as mtmd does for an image.
    void embd(const float* data, int n, bool wantLogits) {
        llama_batch_ext_clear(batch);
        int32_t idx = -1;
        for (int i = 0; i < n; ++i) {
            const llama_embd e{data + static_cast<size_t>(i) * nEmbd, 1, static_cast<size_t>(nEmbd)};
            idx = llama_batch_ext_add_embd(batch, 0, e);
            if (idx < 0) {
                std::fprintf(stderr, "embd_probe: add_embd returned %d\n", idx);
                std::exit(1);
            }
            const llama_pos p = pos++;
            llama_batch_ext_set_pos(batch, idx, &p);
        }
        if (wantLogits && idx >= 0) llama_batch_ext_set_output_logits(batch, idx, true);
        process("embd");
    }
    std::vector<float> logits() {
        const float* l = llama_get_logits_ith(ctx, -1);
        if (!l) {
            std::fprintf(stderr, "embd_probe: no logits\n");
            std::exit(1);
        }
        return std::vector<float>(l, l + nVocab);
    }
    // Greedy continuation from the current logits.
    std::vector<llama_token> greedy(int n, double* msPerToken = nullptr) {
        std::vector<llama_token> out;
        std::vector<float> l = logits();
        const double t0 = nowMs();
        for (int i = 0; i < n; ++i) {
            const llama_token t = static_cast<llama_token>(std::max_element(l.begin(), l.end()) - l.begin());
            out.push_back(t);
            if (llama_vocab_is_eog(vocab, t) || i + 1 == n) break;
            tokens({t}, true);
            l = logits();
        }
        if (msPerToken && out.size() > 1) *msPerToken = (nowMs() - t0) / static_cast<double>(out.size() - 1);
        return out;
    }
};

std::vector<int> topK(const std::vector<float>& l, int k) {
    std::vector<int> idx(l.size());
    for (size_t i = 0; i < l.size(); ++i) idx[i] = static_cast<int>(i);
    std::partial_sort(idx.begin(), idx.begin() + k, idx.end(), [&](int a, int b) { return l[a] > l[b]; });
    idx.resize(k);
    return idx;
}

struct Compare {
    bool sameArgmax = false;
    int top5Overlap = 0;
    double maxAbsDiff = 0, cosine = 0, maxAbsRef = 0;
    bool finite = true;
};

Compare compare(const std::vector<float>& ref, const std::vector<float>& x) {
    Compare c;
    double dot = 0, na = 0, nb = 0;
    for (size_t i = 0; i < ref.size(); ++i) {
        if (!std::isfinite(x[i])) c.finite = false;
        c.maxAbsDiff = std::max(c.maxAbsDiff, static_cast<double>(std::fabs(ref[i] - x[i])));
        c.maxAbsRef = std::max(c.maxAbsRef, static_cast<double>(std::fabs(ref[i])));
        dot += static_cast<double>(ref[i]) * x[i];
        na += static_cast<double>(ref[i]) * ref[i];
        nb += static_cast<double>(x[i]) * x[i];
    }
    c.cosine = dot / std::sqrt(na * nb);
    const auto a = topK(ref, 5), b = topK(x, 5);
    c.sameArgmax = a[0] == b[0];
    for (int i : a) c.top5Overlap += std::count(b.begin(), b.end(), i) > 0;
    return c;
}

std::string jsonStr(const std::string& s) {
    std::string o = "\"";
    for (char ch : s) {
        if (ch == '"' || ch == '\\') o += '\\', o += ch;
        else if (ch == '\n') o += "\\n";
        else if (static_cast<unsigned char>(ch) < 0x20) o += ' ';
        else o += ch;
    }
    return o + "\"";
}

std::string cmpJson(const Compare& c) {
    std::ostringstream o;
    o << "{\"same_argmax\":" << (c.sameArgmax ? "true" : "false") << ",\"top5_overlap\":" << c.top5Overlap
      << ",\"max_abs_diff\":" << c.maxAbsDiff << ",\"max_abs_logit\":" << c.maxAbsRef << ",\"cosine\":" << c.cosine
      << ",\"finite\":" << (c.finite ? "true" : "false") << "}";
    return o.str();
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s MODEL.gguf [--json OUT] [--ngl N] [--verbose]\n", argv[0]);
        return 2;
    }
    const char* modelPath = argv[1];
    std::string jsonPath;
    int ngl = 99;  // as edgeagent-llm (llama-server -ngl 99)
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--json" && i + 1 < argc) jsonPath = argv[++i];
        else if (a == "--ngl" && i + 1 < argc) ngl = std::atoi(argv[++i]);
        else if (a == "--verbose") gVerbose = true;
        else {
            std::fprintf(stderr, "embd_probe: unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    llama_log_set(logCb, nullptr);
    llama_backend_init();

    std::ostringstream js;
    js << "{\"model\":" << jsonStr(modelPath) << ",\"ngl\":" << ngl;
    const long availStart = availKb(), rssStart = rssKb();

    Probe p;
    llama_model_params mp = llama_model_default_params();
    mp.n_gpu_layers = ngl;
    const double tLoad0 = nowMs();
    p.model = llama_model_load_from_file(modelPath, mp);
    if (!p.model) {
        std::fprintf(stderr, "embd_probe: model load failed\n");
        return 1;
    }
    llama_context_params cp = llama_context_default_params();
    cp.n_ctx = 4096;  // as edgeagent-llm (-c 4096 -np 1)
    p.ctx = llama_init_from_model(p.model, cp);
    if (!p.ctx) {
        std::fprintf(stderr, "embd_probe: context failed\n");
        return 1;
    }
    const double loadMs = nowMs() - tLoad0;
    p.vocab = llama_model_get_vocab(p.model);
    p.nEmbd = llama_model_n_embd_inp(p.model);
    p.nVocab = llama_vocab_n_tokens(p.vocab);
    p.batch = llama_batch_ext_init(p.ctx);
    const long availLoaded = availKb(), rssLoaded = rssKb();
    std::printf("model: n_embd_inp %d, n_embd %d, vocab %d, load %.0f ms\n", p.nEmbd, llama_model_n_embd(p.model),
                p.nVocab, loadMs);
    std::printf("memory: MemAvailable %ld -> %ld MiB (-%ld), VmRSS %ld -> %ld MiB\n", availStart / 1024,
                availLoaded / 1024, (availStart - availLoaded) / 1024, rssStart / 1024, rssLoaded / 1024);

    TokenRows rows;
    std::string err;
    if (!rows.open(modelPath, p.nEmbd, err)) {
        std::fprintf(stderr, "embd_probe: %s\n", err.c_str());
        return 1;
    }
    std::printf("token_embd.weight: %s, %d rows of %zu bytes\n", ggml_type_name(rows.type), rows.nVocab, rows.rowBytes);
    js << ",\"n_embd_inp\":" << p.nEmbd << ",\"n_vocab\":" << p.nVocab << ",\"load_ms\":" << loadMs
       << ",\"token_embd_type\":" << jsonStr(ggml_type_name(rows.type))
       << ",\"mem\":{\"avail_start_kb\":" << availStart << ",\"avail_loaded_kb\":" << availLoaded
       << ",\"rss_start_kb\":" << rssStart << ",\"rss_loaded_kb\":" << rssLoaded << "}";

    // ---- 1. equivalence ----------------------------------------------------------------------
    const std::string prompt =
        "<|im_start|>system\nYou are a diagnostic assistant on an embedded Linux device.<|im_end|>\n"
        "<|im_start|>user\nThe camera service failed twice after a restart and its memory grew to 212 MiB. "
        "What should be checked first?<|im_end|>\n<|im_start|>assistant\n";
    const std::vector<llama_token> toks = p.tokenize(prompt);
    const int n = static_cast<int>(toks.size());
    std::vector<float> all(static_cast<size_t>(n) * p.nEmbd);
    for (int i = 0; i < n; ++i) rows.row(toks[i], all.data() + static_cast<size_t>(i) * p.nEmbd);
    const int a = n / 3, b = 2 * n / 3;  // the middle third as embeddings in the mixed path

    p.reset();
    p.tokens(toks, true);
    const std::vector<float> refLogits = p.logits();
    const std::vector<llama_token> refGen = p.greedy(24);

    p.reset();
    p.embd(all.data(), n, true);
    const std::vector<float> embLogits = p.logits();
    const std::vector<llama_token> embGen = p.greedy(24);

    p.reset();
    p.tokens(std::vector<llama_token>(toks.begin(), toks.begin() + a), false);
    p.embd(all.data() + static_cast<size_t>(a) * p.nEmbd, b - a, false);
    p.tokens(std::vector<llama_token>(toks.begin() + b, toks.end()), true);
    const std::vector<float> mixLogits = p.logits();
    const std::vector<llama_token> mixGen = p.greedy(24);

    p.reset();  // control: the same three batches, all tokens
    p.tokens(std::vector<llama_token>(toks.begin(), toks.begin() + a), false);
    p.tokens(std::vector<llama_token>(toks.begin() + a, toks.begin() + b), false);
    p.tokens(std::vector<llama_token>(toks.begin() + b, toks.end()), true);
    const std::vector<float> splitLogits = p.logits();

    auto text = [&](const std::vector<llama_token>& g) {
        std::string s;
        for (llama_token t : g) s += p.piece(t);
        return s;
    };
    const Compare ce = compare(refLogits, embLogits), cm = compare(refLogits, mixLogits);
    const Compare cs = compare(refLogits, splitLogits), cms = compare(splitLogits, mixLogits);
    std::printf("\nequivalence (%d prompt tokens; mixed: tokens [0,%d) + embeddings [%d,%d) + tokens [%d,%d))\n", n, a,
                a, b, b, n);
    std::printf("  all embeddings: argmax %s, top-5 %d/5, max |diff| %.4g (max |logit| %.3g), cosine %.6f\n",
                ce.sameArgmax ? "same" : "DIFFERENT", ce.top5Overlap, ce.maxAbsDiff, ce.maxAbsRef, ce.cosine);
    std::printf("  mixed:          argmax %s, top-5 %d/5, max |diff| %.4g, cosine %.6f\n", cm.sameArgmax ? "same" : "DIFFERENT",
                cm.top5Overlap, cm.maxAbsDiff, cm.cosine);
    std::printf("  split control:  argmax %s, top-5 %d/5, max |diff| %.4g, cosine %.6f  (three token batches vs one)\n",
                cs.sameArgmax ? "same" : "DIFFERENT", cs.top5Overlap, cs.maxAbsDiff, cs.cosine);
    std::printf("  mixed vs split: argmax %s, top-5 %d/5, max |diff| %.4g, cosine %.6f  (same batches, middle as embeddings)\n",
                cms.sameArgmax ? "same" : "DIFFERENT", cms.top5Overlap, cms.maxAbsDiff, cms.cosine);
    std::printf("  greedy (tokens):     %s\n", text(refGen).c_str());
    std::printf("  greedy (embeddings): %s%s\n", text(embGen).c_str(), embGen == refGen ? "  [same]" : "  [DIFFERENT]");
    std::printf("  greedy (mixed):      %s%s\n", text(mixGen).c_str(), mixGen == refGen ? "  [same]" : "  [DIFFERENT]");
    js << ",\"equivalence\":{\"prompt_tokens\":" << n << ",\"mixed_embd_range\":[" << a << "," << b << "]"
       << ",\"all_embd\":" << cmpJson(ce) << ",\"mixed\":" << cmpJson(cm) << ",\"split_control\":" << cmpJson(cs)
       << ",\"mixed_vs_split\":" << cmpJson(cms)
       << ",\"greedy_tokens\":" << jsonStr(text(refGen)) << ",\"greedy_all_embd_same\":" << (embGen == refGen ? "true" : "false")
       << ",\"greedy_mixed_same\":" << (mixGen == refGen ? "true" : "false") << "}";

    // ---- 2. cost -----------------------------------------------------------------------------
    // Soft tokens: random directions with the mean norm of 2,000 real token rows.
    std::mt19937 rng(20261224);
    double normSum = 0;
    std::vector<float> r(p.nEmbd);
    std::uniform_int_distribution<int> anyTok(0, rows.nVocab - 1);
    for (int i = 0; i < 2000; ++i) {
        rows.row(anyTok(rng), r.data());
        double s = 0;
        for (float x : r) s += static_cast<double>(x) * x;
        normSum += std::sqrt(s);
    }
    const double meanNorm = normSum / 2000;
    const std::vector<llama_token> prefix = p.tokenize(
        "<|im_start|>system\nYou are a diagnostic assistant on an embedded Linux device.<|im_end|>\n<|im_start|>user\nTelemetry:");
    const std::vector<llama_token> suffix =
        p.tokenize("\nDescribe the state of the system in one sentence.<|im_end|>\n<|im_start|>assistant\n");
    std::printf("\ncost (mean token-row norm %.3f; prefix %zu, suffix %zu tokens; median of 3)\n", meanNorm, prefix.size(),
                suffix.size());
    std::printf("  %4s  %10s  %10s  %9s  %11s  %8s\n", "K", "embd ms", "text ms", "suffix ms", "ms/token", "finite");
    js << ",\"mean_token_norm\":" << meanNorm << ",\"cost\":[";
    std::normal_distribution<float> gauss(0.f, 1.f);
    bool firstK = true;
    for (int K : {16, 32, 64, 128}) {
        std::vector<double> tEmbd, tText, tSuffix, tGen;
        bool finite = true;
        for (int rep = 0; rep < 3; ++rep) {
            std::vector<float> soft(static_cast<size_t>(K) * p.nEmbd);
            for (int k = 0; k < K; ++k) {
                double s = 0;
                float* v = soft.data() + static_cast<size_t>(k) * p.nEmbd;
                for (int j = 0; j < p.nEmbd; ++j) v[j] = gauss(rng), s += static_cast<double>(v[j]) * v[j];
                const float scale = static_cast<float>(meanNorm / std::sqrt(s));
                for (int j = 0; j < p.nEmbd; ++j) v[j] *= scale;
            }
            // Soft tokens.
            p.reset();
            p.tokens(prefix, false);
            double t0 = nowMs();
            p.embd(soft.data(), K, false);
            tEmbd.push_back(nowMs() - t0);
            t0 = nowMs();
            p.tokens(suffix, true);
            tSuffix.push_back(nowMs() - t0);
            for (float x : p.logits()) finite = finite && std::isfinite(x);
            double msTok = 0;
            p.greedy(32, &msTok);
            tGen.push_back(msTok);
            // The same number of text tokens, for comparison.
            std::vector<llama_token> filler(K);
            for (auto& t : filler) t = anyTok(rng);
            p.reset();
            p.tokens(prefix, false);
            t0 = nowMs();
            p.tokens(filler, false);
            tText.push_back(nowMs() - t0);
        }
        std::printf("  %4d  %10.1f  %10.1f  %9.1f  %11.1f  %8s\n", K, median(tEmbd), median(tText), median(tSuffix),
                    median(tGen), finite ? "yes" : "NO");
        js << (firstK ? "" : ",") << "{\"k\":" << K << ",\"embd_ms\":" << median(tEmbd) << ",\"text_ms\":" << median(tText)
           << ",\"suffix_ms\":" << median(tSuffix) << ",\"gen_ms_per_token\":" << median(tGen)
           << ",\"finite\":" << (finite ? "true" : "false") << "}";
        firstK = false;
    }
    const long availEnd = availKb(), rssEnd = rssKb(), hwm = hwmKb();
    std::printf("\nmemory at the end: MemAvailable %ld MiB (start %ld), VmRSS %ld MiB, VmHWM %ld MiB\n", availEnd / 1024,
                availStart / 1024, rssEnd / 1024, hwm / 1024);
    js << "],\"mem_end\":{\"avail_kb\":" << availEnd << ",\"rss_kb\":" << rssEnd << ",\"hwm_kb\":" << hwm << "}}";

    if (!jsonPath.empty()) {
        std::ofstream out(jsonPath);
        out << js.str() << "\n";
    }
    std::fclose(rows.f);
    llama_batch_ext_free(p.batch);
    llama_free(p.ctx);
    llama_model_free(p.model);
    llama_backend_free();
    return 0;
}
