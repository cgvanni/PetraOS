/* petrallm.cpp -- Bare-metal PetraOS / Windows PE32+ GGUF v3 LLM Inference Engine
 * targeting AMD Radeon RX 6900 XT (gfx1030 via petragpu.dll) with AVX2 multi-thread
 * CPU fallback & built-in GPU-vs-CPU verification.
 *
 * Supports Qwen2 / Qwen2.5 / Llama GGUF v3 models (Q8_0 & F32 tensors, GPT-2 BPE
 * tokenizer, ChatML prompt formatting, NeoX RoPE, QKV bias, GQA, SwiGLU).
 *
 * Usage:
 *   petrallm                                     (runs default Qwen2.5-1.5B on C:\models\)
 *   petrallm <model.gguf> [options]
 *     -p "<prompt>"    Prompt text (default: OS kernel question)
 *     -n <tokens>      Max tokens to generate (default: 96)
 *     -t <temp>        Temperature, 0 = greedy argmax (default: 0.0)
 *     --cpu            Force AVX2 CPU backend even when RX 6900 XT is present
 *     --verify         Cross-check GPU vs CPU Q8_0 GEMV on layer 0 before generating
 *     --raw            Do not wrap prompt in ChatML <|im_start|> template
 *     -i               Interactive multi-turn chat mode
 *     --threads <N>    CPU threads (default: min(logical CPUs, 12))
 *     --spin-us <N>    Microseconds a worker thread spins after a task before it blocks (default:
 * 1000)
 *     --lm-head-q8     Store a Q6_K LM head as Q8_BF16 (1.125 B/weight) instead of Q6_BF16 (0.875
 * B/weight)
 *     --no-fused-argmax  Greedy decoding: LM-head GEMV + argmax_p1/p2 instead of the GEMV with
 * argmax epilogue
 *     --baseline-code  Run the copy of this file compiled without /arch:AVX2 (petrallm_main.cpp)
 */
#define _CRT_SECURE_NO_WARNINGS
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <atomic>
#include <thread>
#pragma comment(lib, "synchronization.lib") /* WaitOnAddress, WakeByAddressAll */

/* ------------------------------------------- petragpu.dll Ring-3 ABI */

#include "petragpu_abi.h"

/* tools\targets.py compiles this file twice: with /arch:AVX2 (MSVC defines __AVX2__ and may emit
   AVX2, FMA, F16C and BMI instructions anywhere) and without /arch (SSE2 code generation; the
   hand-written AVX2 kernels then run only after the g_has_avx2 checks). Each copy has its own
   namespace. petrallm_main.cpp holds main() and calls the AVX2 copy only on x86-64-v3 CPUs. */
bool petrallm_cpu_caps(bool &avx2_fma, bool &f16c); /* petrallm_main.cpp */
#ifdef __AVX2__
#define PETRALLM_COPY    pllm_avx2
#define PETRALLM_CODEGEN "AVX2 build (x86-64-v3)"
#else
#define PETRALLM_COPY    pllm_base
#define PETRALLM_CODEGEN "baseline build (x86-64)"
#endif
namespace PETRALLM_COPY
{

#include "petrallm_shaders.inl"
#include "petrallm_base.inl"
#include "petrallm_gguf.inl"
#include "petrallm_gpu.inl"
#include "petrallm_cpu.inl"
#include "petrallm_model.inl"
#include "petrallm_generate.inl"
#include "petrallm_selftest.inl"

int petrallm_main(int argc, char **argv)
{
    std::string model_path = "C:\\models\\qwen2.5-1.5b-instruct-q8_0.gguf";
    std::string prompt = "Explain in three short sentences what an operating system kernel does.";
    std::string log_path;
    int max_gen = 2048; /* a thinking model spends a few hundred tokens before the answer */
    bool max_gen_set = false;
    int gpu_layers_override = -1;
    uint32_t ctx_override = 0;
    float temp = 0.0f;
    bool force_cpu = false;
    bool force_hybrid = false;
    bool verify_mode = false;
    bool profile_mode = false;
    bool inspect_mode = false;
    bool raw_mode = false;
    bool interactive = false;
    bool serve_mode = false;
    std::string serve_pipe = "\\\\.\\pipe\\petra_llm";
    bool selftest = false;
    bool stream_ple = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];

        if (a == "--cpu") {
            force_cpu = true;
        } else if (a == "--hybrid") {
            force_hybrid = true;
        } else if (a == "--verify") {
            verify_mode = true;
        } else if (a == "--profile") {
            profile_mode = true;
            g_profile = true;
        } else if (a == "--inspect") {
            inspect_mode = true;
        } else if (a == "--raw") {
            raw_mode = true;
        } else if (a == "--selftest") {
            selftest = true;
        } else if (a == "--serve") {
            serve_mode = true;

            if (i + 1 < argc && strncmp(argv[i + 1], "\\\\.\\pipe\\", 9) == 0) {
                serve_pipe = argv[++i];
            }
        } else if (a == "--force-tsc") {
            g_force_tsc = true;
        } else if (a == "--stream-ple") {
            stream_ple = true;
        } else if (a == "-i") {
            interactive = true;
        } else if (a == "-p" && i + 1 < argc) {
            prompt = argv[++i];
        } else if (a == "-f" && i + 1 < argc) {
            FILE *pf = fopen(argv[++i], "rb");
            if (!pf) {
                fprintf(stderr, "petrallm: cannot open prompt file '%s'\n", argv[i]);
                return 1;
            }

            fseek(pf, 0, SEEK_END);
            long sz = ftell(pf);
            fseek(pf, 0, SEEK_SET);

            if (sz > 0) {
                prompt.resize((size_t)sz);
                size_t nr = fread(&prompt[0], 1, (size_t)sz, pf);
                prompt.resize(nr);
            }

            fclose(pf);
        } else if (a == "-n" && i + 1 < argc) {
            max_gen = atoi(argv[++i]);
            max_gen_set = true;
        } else if ((a == "-ngl" || a == "--gpu-layers") && i + 1 < argc) {
            gpu_layers_override = atoi(argv[++i]);
        } else if (a == "--ctx" && i + 1 < argc) {
            ctx_override = (uint32_t)atoi(argv[++i]);
        } else if (a == "-t" && i + 1 < argc) {
            temp = (float)atof(argv[++i]);
        } else if (a == "-o" && i + 1 < argc) {
            log_path = argv[++i];
        } else if (a == "--threads" && i + 1 < argc) {
            g_threads_opt = atoi(argv[++i]);
        } else if (a == "--spin-us" && i + 1 < argc) {
            worker_pool().spin_us = std::max(0.0, atof(argv[++i]));
        } else if (a == "--lm-head-q8") {
            g_lm_head_q8 = true;
        } else if (a == "--qsa-gpu-cap" && i + 1 < argc) {
            g_qsa_gpu_cap = (uint32_t)std::max(0, atoi(argv[++i]));
        } else if (a == "--no-fused-argmax") {
            g_lm_fused_argmax = false;
        } else if (a == "-h" || a == "--help") {
            printf("Usage: petrallm [model.gguf] [-p \"prompt\"] [-f prompt.txt] [-n tokens "
                   "(default 2048)] [--ctx N] [-ngl N] [-t temp] [-o logfile] [--inspect] [--cpu] "
                   "[--hybrid] [--verify] [--profile] [--raw] [--stream-ple] [--threads N] "
                   "[--spin-us N] [--lm-head-q8] [--qsa-gpu-cap tokens (default 8192)] "
                   "[--no-fused-argmax] [--baseline-code] [--selftest] [-i]\n");
            return 0;
        } else if (a[0] != '-') {
            model_path = a;
        }
    }

    if (interactive && !max_gen_set) {
        max_gen = 2048;
    }

    petrallm_cpu_caps(g_has_avx2, g_has_f16c);
    clock_init();

    if (selftest) {
        return run_selftest();
    }

    /* Auto-save transcript & tok/s stats to C:\petrallm.log when running on PetraOS
       (M7: never auto-log private --serve client replies to a shared public file). */
    if (!serve_mode && log_path.empty() && LoadLibraryA("petragpu.dll") != nullptr) {
        log_path = "C:\\petrallm.log";
    }

    if (!log_path.empty()) {
        g_logf = fopen(log_path.c_str(), "wb");
    }

    QwenModel M;

    if (!M.load(model_path.c_str(), force_cpu, verify_mode, force_hybrid, ctx_override,
                inspect_mode, gpu_layers_override, stream_ple)) {
        M.gpu.shutdown();

        if (g_logf) {
            fflush(g_logf);
            fclose(g_logf);
            g_logf = nullptr;
        }

        return 1;
    }

    if (inspect_mode) {
        if (g_logf) {
            fflush(g_logf);
            fclose(g_logf);
            g_logf = nullptr;
        }

        return 0;
    }

    if (verify_mode) {
        M.verify_layer0_gpu();
    }

    if (profile_mode) {
        M.profile_gpu_phases();
    }

    if (serve_mode) {
        auto json_escape = [](const char *s, size_t n) -> std::string {
            std::string out;
            out.reserve(n + 8);
            for (size_t k = 0; k < n; k++) {
                unsigned char c = (unsigned char)s[k];
                if (c == '"') {
                    out += "\\\"";
                } else if (c == '\\') {
                    out += "\\\\";
                } else if (c == '\n') {
                    out += "\\n";
                } else if (c == '\r') {
                    out += "\\r";
                } else if (c == '\t') {
                    out += "\\t";
                } else if (c < 0x20) {
                    char hb[8];
                    snprintf(hb, sizeof hb, "\\u%04x", (unsigned)c);
                    out += hb;
                } else {
                    out.push_back((char)c);
                }
            }
            return out;
        };
        auto json_get_str = [](const std::string &j, const char *key, std::string &val) -> bool {
            std::string pat = std::string("\"") + key + "\"";

            size_t p = j.find(pat);
            if (p == std::string::npos) {
                return false;
            }

            p = j.find(':', p + pat.size());
            if (p == std::string::npos) {
                return false;
            }

            p++;
            while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) {
                p++;
            }

            if (p >= j.size() || j[p] != '"') {
                return false;
            }

            p++;
            val.clear();
            while (p < j.size() && j[p] != '"') {
                if (j[p] == '\\' && p + 1 < j.size()) {
                    char nx = j[++p];
                    if (nx == 'n') {
                        val.push_back('\n');
                    } else if (nx == 'r') {
                        val.push_back('\r');
                    } else if (nx == 't') {
                        val.push_back('\t');
                    } else {
                        val.push_back(nx);
                    }
                } else {
                    val.push_back(j[p]);
                }

                p++;
            }
            return true;
        };
        /* "messages":[{"role":"user","content":"..."},...], the last key of the request */
        auto json_get_messages = [&json_get_str](const std::string &j) {
            std::vector<ChatTurn> out;
            size_t p = j.find("\"messages\":[");
            while (p != std::string::npos && (p = j.find("\"role\":", p)) != std::string::npos) {
                size_t next = j.find("\"role\":", p + 7);
                std::string one = j.substr(p, next == std::string::npos ? next : next - p);
                ChatTurn t;

                if (json_get_str(one, "role", t.role) && json_get_str(one, "content", t.text) &&
                    (t.role == "user" || t.role == "assistant")) {
                    out.push_back(t);
                }

                p = next;
            }
            return out;
        };
        auto json_get_num = [](const std::string &j, const char *key, double &val) -> bool {
            std::string pat = std::string("\"") + key + "\"";

            size_t p = j.find(pat);
            if (p == std::string::npos) {
                return false;
            }

            p = j.find(':', p + pat.size());
            if (p == std::string::npos) {
                return false;
            }

            p++;
            while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) {
                p++;
            }

            if (p >= j.size()) {
                return false;
            }

            char *endp = nullptr;
            double v = strtod(j.c_str() + p, &endp);

            if (endp == j.c_str() + p) {
                return false;
            }

            val = v;
            return true;
        };
        auto pipe_write_all = [](HANDLE hp, const void *buf, size_t len) -> bool {
            const char *cp = (const char *)buf;
            size_t off = 0;
            while (off < len) {
                DWORD wr = 0;
                if (!WriteFile(hp, cp + off, (DWORD)(len - off), &wr, nullptr) || wr == 0) {
                    return false;
                }

                off += wr;
            }
            return true;
        };
        struct PipeSinkCtx {
            HANDLE hp;
            const GenStats *st = nullptr;
            uint32_t n_ctx = 0;
            int dropped = 0; /* turns that did not fit */
            bool started = false;
            std::atomic<bool> broken{false};
        };
        auto pipe_sink = [](void *vctx, const char *data, size_t len) {
            PipeSinkCtx *ctx = (PipeSinkCtx *)vctx;
            if (!ctx || ctx->broken.load(std::memory_order_relaxed) || !len) {
                return;
            }

            std::string line;
            char nb[200];

            if (!ctx->started) { /* the numbers of the prompt come before the first word */
                ctx->started = true;
                double pf = ctx->st->prefill_ms;
                snprintf(nb, sizeof nb,
                         "{\"stats\":true,\"prompt_tokens\":%u,\"prefill_ms\":%.1f,\"prefill_tok_"
                         "s\":%.1f,\"n_ctx\":%u,\"dropped\":%d}\n",
                         (unsigned)ctx->st->prompt_tokens, pf,
                         pf > 0 ? ctx->st->prompt_tokens * 1000.0 / pf : 0.0, (unsigned)ctx->n_ctx,
                         ctx->dropped);
                line = nb;
            }

            line += "{\"delta\":\"";
            for (size_t k = 0; k < len; k++) {
                unsigned char c = (unsigned char)data[k];
                if (c == '"') {
                    line += "\\\"";
                } else if (c == '\\') {
                    line += "\\\\";
                } else if (c == '\n') {
                    line += "\\n";
                } else if (c == '\r') {
                    line += "\\r";
                } else if (c == '\t') {
                    line += "\\t";
                } else if (c < 0x20) {
                    char hb[8];
                    snprintf(hb, sizeof hb, "\\u%04x", (unsigned)c);
                    line += hb;
                } else {
                    line.push_back((char)c);
                }
            }
            snprintf(nb, sizeof nb, "\",\"n\":%d,\"ms\":%.0f}\n",
                     ctx->st->live.load(std::memory_order_relaxed), now_ms() - ctx->st->decode_t0);
            line += nb;

            DWORD wr = 0;
            if (!WriteFile(ctx->hp, line.data(), (DWORD)line.size(), &wr, nullptr) ||
                wr != line.size()) {
                ctx->broken.store(true, std::memory_order_relaxed);
            }
        };

        HANDLE hPipe = CreateNamedPipeA(serve_pipe.c_str(), PIPE_ACCESS_DUPLEX,
                                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536,
                                        65536, 0, nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) {
            fprintf(stderr, "petrallm --serve: CreateNamedPipeA(%s) failed (err=%lu)\n",
                    serve_pipe.c_str(), (unsigned long)GetLastError());
            worker_pool().shutdown();
            M.gpu.shutdown();

            if (g_logf) {
                fclose(g_logf);
                g_logf = nullptr;
            }

            return 1;
        }

        printf("petrallm: serving resident model '%s' on %s (gpu=%s, ctx=%u)\n", model_path.c_str(),
               serve_pipe.c_str(), M.use_gpu ? "yes" : "no", (unsigned)M.cfg.n_ctx);
        fflush(stdout);
        bool shutting_down = false;
        for (;;) {
            BOOL ok = ConnectNamedPipe(hPipe, nullptr);
            if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
                Sleep(10);
                continue;
            }

            std::string req;
            char rbuf[4096];
            while (req.size() < 262144u) {
                DWORD got = 0;
                if (!ReadFile(hPipe, rbuf, sizeof rbuf, &got, nullptr) || got == 0) {
                    break;
                }

                req.append(rbuf, got);

                if (req.find('\n') != std::string::npos) {
                    break;
                }
            }
            std::string op;

            if (json_get_str(req, "op", op) && op == "ping") {
                std::string resp = std::string("{\"ok\":true,\"model\":\"") +
                                   json_escape(model_path.c_str(), model_path.size()) +
                                   "\",\"gpu\":" + (M.use_gpu ? "true" : "false") +
                                   ",\"n_ctx\":" + std::to_string(M.cfg.n_ctx) + "}\n";
                pipe_write_all(hPipe, resp.data(), resp.size());
            } else if (op == "shutdown") {
                const char *bye = "{\"ok\":true,\"shutting_down\":true}\n";
                pipe_write_all(hPipe, bye, strlen(bye));
                shutting_down = true;
            } else {
                std::string req_prompt, req_sys;

                if (!json_get_str(req, "prompt", req_prompt)) {
                    const char *err = "{\"error\":\"missing prompt\"}\n";
                    pipe_write_all(hPipe, err, strlen(err));
                } else {
                    json_get_str(req, "system", req_sys);
                    double d_max = (double)max_gen, d_temp = (double)temp;
                    json_get_num(req, "max_tokens", d_max);
                    json_get_num(req, "temperature", d_temp);

                    int r_max = (int)d_max;
                    if (r_max < 1) {
                        r_max = 1;
                    }

                    if (r_max > 8192) {
                        r_max = 8192;
                    }

                    bool r_raw = raw_mode || (req.find("\"raw\":true") != std::string::npos);

                    if (M.is_qwen4exp) {
                        M.reset_qwen4exp_state();
                    } else {
                        M.reset_recurrent_state();
                    }

                    std::vector<int> ids;
                    auto turns = json_get_messages(req);
                    /* "context": use at most this many tokens of the model's window */
                    double d_ctx = 0;

                    uint32_t ctx = M.cfg.n_ctx;
                    if (json_get_num(req, "context", d_ctx) && d_ctx >= 256 && d_ctx < ctx) {
                        ctx = (uint32_t)d_ctx;
                    }

                    int dropped = 0;

                    if (turns.size() > 1 && !r_raw) {
                        dropped =
                            build_chatml_conversation(M, turns, ids, req_sys, (uint32_t)r_max, ctx);
                    } else {
                        build_chatml_prompt(M, req_prompt, r_raw, ids, req_sys);
                    }

                    uint32_t pos = 0;
                    GenStats st;
                    PipeSinkCtx sctx;
                    sctx.hp = hPipe;
                    sctx.st = &st;
                    sctx.n_ctx = ctx;
                    sctx.dropped = dropped;

                    if (ids.size() + 16u > ctx) {
                        char big[128];
                        snprintf(big, sizeof big,
                                 "{\"error\":\"context_full\",\"prompt_tokens\":%u,\"n_ctx\":%u}\n",
                                 (unsigned)ids.size(), (unsigned)ctx);
                        pipe_write_all(hPipe, big, strlen(big));
                        sctx.broken.store(true, std::memory_order_relaxed);
                    } else {
                        r_max = std::min(r_max, (int)(ctx - (uint32_t)ids.size()));
                        generate_reply(M, ids, pos, r_max, (float)d_temp, nullptr, pipe_sink, &sctx,
                                       true, &st, &sctx.broken);
                    }

                    if (!sctx.broken.load(std::memory_order_relaxed)) {
                        if (M.gpu.gpu_err) {
                            const char *ge = "{\"error\":\"gpu_error\"}\n";
                            pipe_write_all(hPipe, ge, strlen(ge));
                        } else {
                            char done_line[400];
                            snprintf(done_line, sizeof done_line,
                                     "{\"done\":true,\"tokens\":%d,\"tok_s\":%.2f,\"prefill_ms\":%."
                                     "1f,\"decode_ms\":%.1f,"
                                     "\"prompt_tokens\":%u,\"prefill_tok_s\":%.1f,\"ctx_used\":%u,"
                                     "\"n_ctx\":%u,\"dropped\":%d,"
                                     "\"stop\":\"%s\",\"gpu\":%s}\n",
                                     st.tokens, st.tok_s, st.prefill_ms, st.decode_ms,
                                     (unsigned)st.prompt_tokens,
                                     st.prefill_ms > 0 ? st.prompt_tokens * 1000.0 / st.prefill_ms
                                                       : 0.0,
                                     (unsigned)st.ctx_used, (unsigned)ctx, dropped, st.stop,
                                     M.use_gpu ? "true" : "false");
                            pipe_write_all(hPipe, done_line, strlen(done_line));
                        }
                    }
                }
            }

            for (int wi = 0; wi < 60; wi++) {
                DWORD av = 0;
                if (!PeekNamedPipe(hPipe, nullptr, 0, nullptr, &av, nullptr)) {
                    break;
                }

                Sleep(5);
            }
            DisconnectNamedPipe(hPipe);

            if (M.gpu.gpu_err || shutting_down) {
                break;
            }
        }
        CloseHandle(hPipe);
    } else if (interactive) {
        printf("\nPetraLLM interactive mode (type 'exit' to quit):\n");
        uint32_t pos = 0;
        int unfed = -1;
        char line[1024];
        while (true) {
            printf("\nYou> ");
            fflush(stdout);

            if (!fgets(line, sizeof line, stdin)) {
                break;
            }

            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = 0;
            }

            if (len == 0) {
                continue;
            }

            if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0) {
                break;
            }

            std::vector<int> ids;

            if (pos == 0) {
                build_chatml_prompt(M, line, raw_mode, ids);
            } else {
                auto push = [&](const std::string &s) {
                    auto v = M.tok.encode(s);
                    ids.insert(ids.end(), v.begin(), v.end());
                };

                if (unfed >= 0) {
                    ids.push_back(unfed);
                }

                if (M.cfg.im_end_id >= 0) {
                    ids.push_back(M.cfg.im_end_id);
                }

                push("\n");

                if (M.cfg.im_start_id >= 0) {
                    ids.push_back(M.cfg.im_start_id);
                }

                push(std::string("user\n") + line);

                if (M.cfg.im_end_id >= 0) {
                    ids.push_back(M.cfg.im_end_id);
                }

                push("\n");

                if (M.cfg.im_start_id >= 0) {
                    ids.push_back(M.cfg.im_start_id);
                }

                push("assistant\n");
            }

            printf("Petra> ");
            fflush(stdout);
            generate_reply(M, ids, pos, max_gen, temp, &unfed);

            if (M.gpu.gpu_err) {
                break;
            }
        }
    } else {
        std::vector<int> ids;
        build_chatml_prompt(M, prompt, raw_mode, ids);
        printf("\nPrompt (%u tok): %s\n\n", (unsigned)ids.size(), prompt.c_str());
        fflush(stdout);
        uint32_t pos = 0;
        generate_reply(M, ids, pos, max_gen, temp);
    }

    int rc = M.gpu.gpu_err ? 1 : 0;
    worker_pool().shutdown();
    M.gpu.shutdown();

    if (g_logf) {
        fclose(g_logf);
        g_logf = nullptr;
    }

    return rc;
}

} /* namespace PETRALLM_COPY */
