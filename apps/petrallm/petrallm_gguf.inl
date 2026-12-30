/* petrallm_gguf.inl -- GGUF files: header, tensors, tokenizer.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- GGUF v3 Metadata & Tensor Index */

enum GgufValType : uint32_t {
    GV_U8 = 0,
    GV_I8 = 1,
    GV_U16 = 2,
    GV_I16 = 3,
    GV_U32 = 4,
    GV_I32 = 5,
    GV_F32 = 6,
    GV_BOOL = 7,
    GV_STR = 8,
    GV_ARR = 9,
    GV_U64 = 10,
    GV_I64 = 11,
    GV_F64 = 12
};

enum GgmlType : uint32_t {
    GGML_F32 = 0,
    GGML_F16 = 1,
    GGML_Q4_0 = 2,
    GGML_Q4_1 = 3,
    GGML_Q5_0 = 6,
    GGML_Q5_1 = 7,
    GGML_Q8_0 = 8,
    GGML_Q2_K = 10,
    GGML_Q3_K = 11,
    GGML_Q4_K = 12,
    GGML_Q5_K = 13,
    GGML_Q6_K = 14,
    GGML_IQ2_XXS = 16,
    GGML_IQ2_XS = 17,
    GGML_IQ3_XXS = 18,
    GGML_IQ1_S = 19,
    GGML_IQ4_NL = 20,
    GGML_IQ3_S = 21,
    GGML_IQ2_S = 22,
    GGML_IQ4_XS = 23,
    GGML_BF16 = 30
};

static const char *ggml_type_name(uint32_t t)
{
    switch (t) {
    case GGML_F32: return "F32";
    case GGML_F16: return "F16";
    case GGML_BF16: return "BF16";
    case GGML_Q4_0: return "Q4_0";
    case GGML_Q4_1: return "Q4_1";
    case GGML_Q5_0: return "Q5_0";
    case GGML_Q5_1: return "Q5_1";
    case GGML_Q8_0: return "Q8_0";
    case GGML_Q2_K: return "Q2_K";
    case GGML_Q3_K: return "Q3_K";
    case GGML_Q4_K: return "Q4_K";
    case GGML_Q5_K: return "Q5_K";
    case GGML_Q6_K: return "Q6_K";
    case GGML_IQ2_XXS: return "IQ2_XXS";
    case GGML_IQ2_XS: return "IQ2_XS";
    case GGML_IQ3_XXS: return "IQ3_XXS";
    case GGML_IQ1_S: return "IQ1_S";
    case GGML_IQ4_NL: return "IQ4_NL";
    case GGML_IQ3_S: return "IQ3_S";
    case GGML_IQ2_S: return "IQ2_S";
    case GGML_IQ4_XS: return "IQ4_XS";
    default: return "UNKNOWN";
    }
}

struct TensorInfo {
    std::string name;
    uint32_t ndims = 0;
    uint64_t dims[4] = {};
    uint32_t type = 0;
    uint64_t offset = 0;     /* relative to shard data_offset */
    uint32_t shard_idx = 0;  /* which split GGUF shard holds this tensor */
    uint64_t abs_offset = 0; /* absolute byte offset inside shards[shard_idx] */

    uint64_t nelements() const
    {
        uint64_t n = 1;
        for (uint32_t i = 0; i < ndims; i++) {
            n *= dims[i];
        }
        return n;
    }

    uint64_t nbytes() const
    {
        uint64_t n = nelements();

        if (type == GGML_F32) {
            return n * 4;
        }

        if (type == GGML_F16 || type == GGML_BF16) {
            return n * 2;
        }

        if (type == GGML_Q4_0) {
            return (n / 32) * sizeof(BlockQ4_0);
        }

        if (type == GGML_Q4_1) {
            return (n / 32) * sizeof(BlockQ4_1);
        }

        if (type == GGML_Q5_0) {
            return (n / 32) * sizeof(BlockQ5_0);
        }

        if (type == GGML_Q5_1) {
            return (n / 32) * sizeof(BlockQ5_1);
        }

        if (type == GGML_Q8_0) {
            return (n / 32) * sizeof(BlockQ8_0);
        }

        if (type == GGML_Q2_K) {
            return (n / 256) * sizeof(BlockQ2_K);
        }

        if (type == GGML_Q3_K) {
            return (n / 256) * sizeof(BlockQ3_K);
        }

        if (type == GGML_Q4_K) {
            return (n / 256) * sizeof(BlockQ4_K);
        }

        if (type == GGML_Q5_K) {
            return (n / 256) * sizeof(BlockQ5_K);
        }

        if (type == GGML_Q6_K) {
            return (n / 256) * sizeof(BlockQ6_K);
        }

        if (type == GGML_IQ4_NL) {
            return (n / 32) * sizeof(BlockIQ4_NL);
        }

        if (type == GGML_IQ4_XS) {
            return (n / 256) * sizeof(BlockIQ4_XS);
        }

        return 0;
    }
};

struct ModelConfig {
    std::string arch;
    std::string name;
    uint32_t n_layers = 0;
    uint32_t nextn_predict_layers = 0;
    uint32_t n_ctx = 2048;
    uint32_t n_embd = 0;
    uint32_t n_ff = 0;
    uint32_t n_heads = 0;
    uint32_t n_kv_heads = 0;
    uint32_t head_dim = 0;
    uint32_t rope_dim = 0;
    uint32_t q_dim = 0;
    uint32_t kv_dim = 0;
    uint32_t vocab_size = 0;
    uint32_t n_experts = 0;
    uint32_t n_experts_used = 0;
    uint32_t n_ff_exp = 0;
    uint32_t n_ff_shexp = 0;
    float rope_freq_base = 1000000.0f;
    float rms_eps = 1e-6f;
    bool rope_neox = true;
    int32_t bos_id = -1;
    int32_t eos_id = -1;
    int32_t im_start_id = -1;
    int32_t im_end_id = -1;
    /* Qwen4-Exp (Hyper-Connections + Gated DeltaNet + QSA + PLE Hashed N-gram) */
    uint32_t hc_count = 0;
    uint32_t hc_low_rank = 0;
    uint32_t ssm_conv_kernel = 4;
    uint32_t ssm_state_size = 128;
    uint32_t ssm_group_count = 16;
    uint32_t ssm_dt_rank = 32;
    uint32_t ssm_inner_size = 4096;
    uint32_t full_attn_interval = 4;
    std::vector<uint8_t> is_recr;
    uint32_t indexer_n_head = 0;
    uint32_t indexer_head_size = 0;
    uint32_t indexer_top_k = 2048;
    std::vector<uint32_t> compress_ratios;
    std::vector<uint32_t> ple_layers;
    uint32_t ple_ngram_size = 0;
    uint32_t ple_heads_per_ngram = 0;
    uint32_t ple_conv_kernel = 0;
    int32_t ple_eos_token_id = 0;
    int32_t ple_image_token_id = 0;
    uint32_t ple_head_dim = 0;
    std::vector<uint64_t> ple_layer_multipliers;
    std::vector<uint64_t> ple_head_offsets;
    std::vector<uint64_t> ple_head_vocab_sizes;
};

/* ------------------------------------------- GPT-2 Byte-Level BPE Tokenizer */

struct Tokenizer {
    std::vector<std::string> vocab;
    std::unordered_map<std::string, int> tok2id;
    std::unordered_map<std::string, int> merge_rank;
    std::unordered_map<uint64_t, uint64_t>
        pair_merge; /* ((id_a<<32)|id_b) -> ((rank<<32)|merged_id) */
    int byte_tok[256];
    std::string b2u[256];
    std::unordered_map<uint32_t, uint8_t> u2b;

    static void append_utf8(std::string &out, uint32_t cp)
    {
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    void init_byte_tables()
    {
        bool direct[256] = {};
        for (int b = 33; b <= 126; b++) {
            direct[b] = true;
        }
        for (int b = 161; b <= 172; b++) {
            direct[b] = true;
        }
        for (int b = 174; b <= 255; b++) {
            direct[b] = true;
        }
        uint32_t extra = 256;
        for (int b = 0; b < 256; b++) {
            uint32_t cp = direct[b] ? (uint32_t)b : extra++;
            b2u[b].clear();
            append_utf8(b2u[b], cp);
            u2b[cp] = (uint8_t)b;
        }
    }

    void build_maps(ModelConfig &cfg)
    {
        init_byte_tables();
        tok2id.reserve(vocab.size() * 2);
        for (int i = 0; i < (int)vocab.size(); i++) {
            tok2id[vocab[i]] = i;
        }
        for (int b = 0; b < 256; b++) {
            auto it = tok2id.find(b2u[b]);
            byte_tok[b] = (it != tok2id.end()) ? it->second : -1;
        }
        pair_merge.clear();

        if (!merge_rank.empty()) {
            pair_merge.reserve(merge_rank.size() * 2);
            std::string merged;
            for (const auto &kv : merge_rank) {
                size_t sp = kv.first.find(' ');
                if (sp == std::string::npos) {
                    continue;
                }

                auto ita = tok2id.find(kv.first.substr(0, sp));
                if (ita == tok2id.end()) {
                    continue;
                }

                auto itb = tok2id.find(kv.first.substr(sp + 1));
                if (itb == tok2id.end()) {
                    continue;
                }

                merged.assign(kv.first, 0, sp);
                merged.append(kv.first, sp + 1, std::string::npos);

                auto itm = tok2id.find(merged);
                if (itm == tok2id.end()) {
                    continue;
                }

                uint64_t key = ((uint64_t)(uint32_t)ita->second << 32) | (uint32_t)itb->second;
                uint64_t val = ((uint64_t)(uint32_t)kv.second << 32) | (uint32_t)itm->second;
                pair_merge[key] = val;
            }
            merge_rank.clear();
        }

        auto it_s = tok2id.find("<|im_start|>");
        if (it_s != tok2id.end()) {
            cfg.im_start_id = it_s->second;
        }

        auto it_e = tok2id.find("<|im_end|>");
        if (it_e != tok2id.end()) {
            cfg.im_end_id = it_e->second;
        }
    }

    static bool is_ascii_letter(unsigned char c)
    {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80;
    }

    static bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }

    void bpe_encode_chunk(const std::string &chunk, std::vector<int> &out) const
    {
        if (chunk.empty()) {
            return;
        }

        const int n = (int)chunk.size();

        /* Fast O(n log n) integer-ID priority-queue BPE (zero string allocations per merge). */
        if (!pair_merge.empty()) {
            struct Node {
                int id, prev, next;
            };
            std::vector<Node> nodes((size_t)n);
            bool all_ok = true;
            for (int i = 0; i < n; i++) {
                int tid = byte_tok[(unsigned char)chunk[i]];
                if (tid < 0) {
                    all_ok = false;
                    break;
                }

                nodes[i] = {tid, i - 1, (i + 1 < n) ? (i + 1) : -1};
            }

            if (all_ok) {
                struct Cand {
                    int rank;
                    int pos;
                    bool operator>(const Cand &o) const
                    {
                        return rank != o.rank ? rank > o.rank : pos > o.pos;
                    }
                };
                std::vector<Cand> heap;
                heap.reserve((size_t)n * 2);
                auto push_pair = [&](int p) {
                    int q = nodes[p].next;
                    if (q < 0) {
                        return;
                    }

                    uint64_t key = ((uint64_t)(uint32_t)nodes[p].id << 32) | (uint32_t)nodes[q].id;

                    auto it = pair_merge.find(key);
                    if (it != pair_merge.end()) {
                        heap.push_back({(int)(it->second >> 32), p});
                        std::push_heap(heap.begin(), heap.end(), std::greater<Cand>());
                    }
                };
                for (int i = 0; i + 1 < n; i++) {
                    push_pair(i);
                }
                while (!heap.empty()) {
                    std::pop_heap(heap.begin(), heap.end(), std::greater<Cand>());
                    Cand c = heap.back();
                    heap.pop_back();

                    int p = c.pos;
                    if (nodes[p].id < 0) {
                        continue;
                    }

                    int q = nodes[p].next;
                    if (q < 0 || nodes[q].id < 0) {
                        continue;
                    }

                    uint64_t key = ((uint64_t)(uint32_t)nodes[p].id << 32) | (uint32_t)nodes[q].id;

                    auto it = pair_merge.find(key);
                    if (it == pair_merge.end() || (int)(it->second >> 32) != c.rank) {
                        continue;
                    }

                    nodes[p].id = (int)(it->second & 0xFFFFFFFFu);
                    nodes[q].id = -1;
                    int r = nodes[q].next;
                    nodes[p].next = r;

                    if (r >= 0) {
                        nodes[r].prev = p;
                    }

                    if (nodes[p].prev >= 0) {
                        push_pair(nodes[p].prev);
                    }

                    if (r >= 0) {
                        push_pair(p);
                    }
                }
                for (int p = 0; p >= 0; p = nodes[p].next) {
                    if (nodes[p].id >= 0) {
                        out.push_back(nodes[p].id);
                    }
                }
                return;
            }
        }

        std::vector<std::string> syms;
        syms.reserve((size_t)n);
        for (unsigned char c : chunk) {
            syms.push_back(b2u[c]);
        }

        while (syms.size() > 1) {
            int best_rank = INT_MAX;
            int best_idx = -1;
            std::string pair;
            for (int i = 0; i + 1 < (int)syms.size(); i++) {
                pair.assign(syms[i]);
                pair.push_back(' ');
                pair.append(syms[i + 1]);

                auto it = merge_rank.find(pair);
                if (it != merge_rank.end() && it->second < best_rank) {
                    best_rank = it->second;
                    best_idx = i;
                }
            }

            if (best_idx < 0) {
                break;
            }

            syms[best_idx] += syms[best_idx + 1];
            syms.erase(syms.begin() + best_idx + 1);
        }

        for (const auto &s : syms) {
            auto it = tok2id.find(s);
            if (it != tok2id.end()) {
                out.push_back(it->second);
            }
        }
    }

    std::vector<int> encode(const std::string &text) const
    {
        /* Clean GPT-2 / Qwen2 pre-tokenizer: splits words (with optional single leading space),
           single digits, newlines, and punctuation runs before BPE merging. */
        std::vector<int> ids;
        size_t i = 0, n = text.size();
        while (i < n) {
            unsigned char c = (unsigned char)text[i];
            if (c == '\r' || c == '\n') {
                size_t j = i + 1;
                while (j < n && (text[j] == '\r' || text[j] == '\n')) {
                    j++;
                }
                bpe_encode_chunk(text.substr(i, j - i), ids);
                i = j;
            } else if (is_ascii_digit(c)) {
                bpe_encode_chunk(text.substr(i, 1), ids);
                i++;
            } else if (c == ' ' && i + 1 < n && is_ascii_letter((unsigned char)text[i + 1])) {
                size_t j = i + 2;
                while (j < n && is_ascii_letter((unsigned char)text[j])) {
                    j++;
                }
                bpe_encode_chunk(text.substr(i, j - i), ids);
                i = j;
            } else if (is_ascii_letter(c)) {
                size_t j = i + 1;
                while (j < n && is_ascii_letter((unsigned char)text[j])) {
                    j++;
                }
                bpe_encode_chunk(text.substr(i, j - i), ids);
                i = j;
            } else if (c == ' ') {
                size_t j = i + 1;
                while (j < n && text[j] == ' ' &&
                       !(j + 1 < n && is_ascii_letter((unsigned char)text[j + 1]))) {
                    j++;
                }
                bpe_encode_chunk(text.substr(i, j - i), ids);
                i = j;
            } else {
                size_t j = i + 1;
                while (j < n) {
                    unsigned char d = (unsigned char)text[j];
                    if (d == ' ' || d == '\r' || d == '\n' || is_ascii_letter(d) ||
                        is_ascii_digit(d)) {
                        break;
                    }

                    j++;
                }
                bpe_encode_chunk(text.substr(i, j - i), ids);
                i = j;
            }
        }
        return ids;
    }

    std::string decode_token(int id) const
    {
        if (id < 0 || id >= (int)vocab.size()) {
            return "";
        }

        const std::string &s = vocab[id];
        std::string out;
        out.reserve(s.size());
        size_t i = 0, n = s.size();
        while (i < n) {
            uint8_t b0 = (uint8_t)s[i];
            uint32_t cp = 0;

            if ((b0 & 0x80) == 0) {
                cp = b0;
                i += 1;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
                cp = ((uint32_t)(b0 & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F);
                i += 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
                cp = ((uint32_t)(b0 & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) |
                     ((uint8_t)s[i + 2] & 0x3F);
                i += 3;
            } else {
                out.push_back((char)b0);
                i += 1;
                continue;
            }

            auto it = u2b.find(cp);
            if (it != u2b.end()) {
                out.push_back((char)it->second);
            } else {
                append_utf8(out, cp);
            }
        }
        return out;
    }
};

/* ------------------------------------------- GGUF Loader */

static bool skip_gguf_val(FileReader &fr, uint32_t vt)
{
    switch (vt) {
    case GV_U8:
    case GV_I8:
    case GV_BOOL: return fr.skip(1);
    case GV_U16:
    case GV_I16: return fr.skip(2);
    case GV_U32:
    case GV_I32:
    case GV_F32: return fr.skip(4);
    case GV_U64:
    case GV_I64:
    case GV_F64: return fr.skip(8);
    case GV_STR: {
        uint64_t len = 0;
        return fr.read_pod(len) && fr.skip(len);
    }
    case GV_ARR: {
        uint32_t et = 0;

        uint64_t n = 0;
        if (!fr.read_pod(et) || !fr.read_pod(n)) {
            return false;
        }

        if (et == GV_U8 || et == GV_I8 || et == GV_BOOL) {
            return fr.skip(n);
        }

        if (et == GV_U16 || et == GV_I16) {
            return fr.skip(n * 2);
        }

        if (et == GV_U32 || et == GV_I32 || et == GV_F32) {
            return fr.skip(n * 4);
        }

        if (et == GV_U64 || et == GV_I64 || et == GV_F64) {
            return fr.skip(n * 8);
        }

        for (uint64_t i = 0; i < n; i++) {
            if (!skip_gguf_val(fr, et)) {
                return false;
            }
        }
        return true;
    }
    }
    return false;
}

static bool read_gguf_val_summary(FileReader &fr, uint32_t vt, std::string &out)
{
    char tmp[128];
    switch (vt) {
    case GV_U8: {
        uint8_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%u", v);
        out = tmp;
        return true;
    }
    case GV_I8: {
        int8_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%d", v);
        out = tmp;
        return true;
    }
    case GV_BOOL: {
        uint8_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        out = v ? "true" : "false";
        return true;
    }
    case GV_U16: {
        uint16_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%u", v);
        out = tmp;
        return true;
    }
    case GV_I16: {
        int16_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%d", v);
        out = tmp;
        return true;
    }
    case GV_U32: {
        uint32_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%u", v);
        out = tmp;
        return true;
    }
    case GV_I32: {
        int32_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%d", v);
        out = tmp;
        return true;
    }
    case GV_F32: {
        float v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%.6g", v);
        out = tmp;
        return true;
    }
    case GV_U64: {
        uint64_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)v);
        out = tmp;
        return true;
    }
    case GV_I64: {
        int64_t v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%lld", (long long)v);
        out = tmp;
        return true;
    }
    case GV_F64: {
        double v;

        if (!fr.read_pod(v)) {
            return false;
        }

        snprintf(tmp, sizeof tmp, "%.6g", v);
        out = tmp;
        return true;
    }
    case GV_STR: {
        uint64_t len = 0;
        if (!fr.read_pod(len)) {
            return false;
        }

        if (len <= 120) {
            std::string s((size_t)len, '\0');

            if (len && !fr.read_exact(&s[0], (size_t)len)) {
                return false;
            }

            out = "\"" + s + "\"";
            return true;
        }

        snprintf(tmp, sizeof tmp, "<str len=%llu>", (unsigned long long)len);
        out = tmp;
        return fr.skip(len);
    }
    case GV_ARR: {
        uint32_t et = 0;

        uint64_t n = 0;
        if (!fr.read_pod(et) || !fr.read_pod(n)) {
            return false;
        }

        if (n <= 64 && (et == GV_U32 || et == GV_I32 || et == GV_BOOL)) {
            out = "[";
            for (uint64_t i = 0; i < n; i++) {
                std::string elem;

                if (!read_gguf_val_summary(fr, et, elem)) {
                    return false;
                }

                if (i) {
                    out += ",";
                }

                out += elem;
            }
            out += "]";
            return true;
        }

        snprintf(tmp, sizeof tmp, "<arr type=%u len=%llu>", et, (unsigned long long)n);
        out = tmp;

        if (et == GV_U8 || et == GV_I8 || et == GV_BOOL) {
            return fr.skip(n);
        }

        if (et == GV_U16 || et == GV_I16) {
            return fr.skip(n * 2);
        }

        if (et == GV_U32 || et == GV_I32 || et == GV_F32) {
            return fr.skip(n * 4);
        }

        if (et == GV_U64 || et == GV_I64 || et == GV_F64) {
            return fr.skip(n * 8);
        }

        for (uint64_t i = 0; i < n; i++) {
            if (!skip_gguf_val(fr, et)) {
                return false;
            }
        }
        return true;
    }
    }
    return false;
}

static bool parse_gguf_shard(FileReader &fr, uint32_t shard_idx, bool load_meta, ModelConfig &cfg,
                             Tokenizer &tok, std::unordered_map<std::string, TensorInfo> &tensors,
                             std::vector<std::string> *kv_log, uint16_t *split_count_out)
{
    char magic[4] = {};
    uint32_t ver = 0;
    uint64_t n_tensors = 0, n_kv = 0;

    if (!fr.read_exact(magic, 4) || memcmp(magic, "GGUF", 4) != 0) {
        return false;
    }

    if (!fr.read_pod(ver) || ver < 2 || ver > 3) {
        return false;
    }

    if (!fr.read_pod(n_tensors) || !fr.read_pod(n_kv)) {
        return false;
    }

    auto is_int_vt = [](uint32_t t) -> bool {
        return t == GV_U8 || t == GV_I8 || t == GV_BOOL || t == GV_U16 || t == GV_I16 ||
               t == GV_U32 || t == GV_I32 || t == GV_U64 || t == GV_I64;
    };
    auto read_u64_val = [&](uint32_t t, uint64_t &out) -> bool {
        switch (t) {
        case GV_U8:
        case GV_BOOL: {
            uint8_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = v;
            return true;
        }
        case GV_I8: {
            int8_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = (uint64_t)(int64_t)v;
            return true;
        }
        case GV_U16: {
            uint16_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = v;
            return true;
        }
        case GV_I16: {
            int16_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = (uint64_t)(int64_t)v;
            return true;
        }
        case GV_U32: {
            uint32_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = v;
            return true;
        }
        case GV_I32: {
            int32_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = (uint64_t)(int64_t)v;
            return true;
        }
        case GV_U64: {
            uint64_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = v;
            return true;
        }
        case GV_I64: {
            int64_t v = 0;
            if (!fr.read_pod(v)) {
                return false;
            }

            out = (uint64_t)v;
            return true;
        }
        default: return false;
        }
    };
    auto read_u32_val = [&](uint32_t t, uint32_t &out) -> bool {
        uint64_t v = 0;
        if (!read_u64_val(t, v)) {
            return false;
        }

        out = (uint32_t)v;
        return true;
    };
    auto read_u64_arr = [&](std::vector<uint64_t> &dst) -> bool {
        uint32_t et = 0;

        uint64_t n = 0;
        if (!fr.read_pod(et) || !fr.read_pod(n) || !is_int_vt(et)) {
            return false;
        }

        dst.resize((size_t)n);
        for (uint64_t j = 0; j < n; j++) {
            if (!read_u64_val(et, dst[(size_t)j])) {
                return false;
            }
        }
        return true;
    };
    auto read_u32_arr = [&](std::vector<uint32_t> &dst) -> bool {
        std::vector<uint64_t> tmp;

        if (!read_u64_arr(tmp)) {
            return false;
        }

        dst.resize(tmp.size());
        for (size_t j = 0; j < tmp.size(); j++) {
            dst[j] = (uint32_t)tmp[j];
        }
        return true;
    };

    uint32_t alignment = 32;
    for (uint64_t i = 0; i < n_kv; i++) {
        std::string key;

        uint32_t vt = 0;
        if (!fr.read_str(key) || !fr.read_pod(vt)) {
            return false;
        }

        auto ends = [&](const char *suf) {
            size_t sl = strlen(suf);
            return key.size() >= sl && key.compare(key.size() - sl, sl, suf) == 0;
        };

        if (key == "general.alignment" && is_int_vt(vt)) {
            if (!read_u32_val(vt, alignment)) {
                return false;
            }

            continue;
        }

        if (key == "split.count" && is_int_vt(vt)) {
            uint32_t sc = 0;
            if (!read_u32_val(vt, sc)) {
                return false;
            }

            if (split_count_out && sc > 1) {
                *split_count_out = (uint16_t)sc;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(sc));
            }

            continue;
        }

        if (!load_meta) {
            if (!skip_gguf_val(fr, vt)) {
                return false;
            }

            continue;
        }

        if (key == "general.architecture" && vt == GV_STR) {
            if (!fr.read_str(cfg.arch)) {
                return false;
            }

            cfg.rope_neox = (cfg.arch.compare(0, 4, "qwen") == 0);

            if (kv_log) {
                kv_log->push_back(key + " = \"" + cfg.arch + "\"");
            }
        } else if (key == "general.name" && vt == GV_STR) {
            if (!fr.read_str(cfg.name)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = \"" + cfg.name + "\"");
            }
        } else if (ends(".block_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_layers)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_layers));
            }
        } else if (ends(".context_length") && is_int_vt(vt)) {
            uint32_t v = 0;
            if (!read_u32_val(vt, v)) {
                return false;
            }

            cfg.n_ctx = std::min(v, 2048u);

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(v));
            }
        } else if (ends(".embedding_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_embd)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_embd));
            }
        } else if (ends(".feed_forward_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_ff)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_ff));
            }
        } else if (ends(".expert_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_experts)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_experts));
            }
        } else if (ends(".expert_used_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_experts_used)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_experts_used));
            }
        } else if (ends(".expert_feed_forward_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_ff_exp)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_ff_exp));
            }
        } else if (ends(".expert_shared_feed_forward_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_ff_shexp)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_ff_shexp));
            }
        } else if (ends(".nextn_predict_layers") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.nextn_predict_layers)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.nextn_predict_layers));
            }
        } else if (ends(".attention.head_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_heads)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_heads));
            }
        } else if (ends(".attention.head_count_kv") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.n_kv_heads)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.n_kv_heads));
            }
        } else if (ends(".attention.key_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.head_dim)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.head_dim));
            }
        } else if (ends(".rope.dimension_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.rope_dim)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.rope_dim));
            }
        } else if (ends(".rope.freq_base") && vt == GV_F32) {
            if (!fr.read_pod(cfg.rope_freq_base)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.rope_freq_base));
            }
        } else if (ends(".attention.layer_norm_rms_epsilon") && vt == GV_F32) {
            if (!fr.read_pod(cfg.rms_eps)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.rms_eps));
            }
        } else if (ends(".hyper_connection.count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.hc_count)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.hc_count));
            }
        } else if (ends(".hyper_connection.low_rank") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.hc_low_rank)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.hc_low_rank));
            }
        } else if (ends(".ssm.conv_kernel") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ssm_conv_kernel)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ssm_conv_kernel));
            }
        } else if (ends(".ssm.state_size") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ssm_state_size)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ssm_state_size));
            }
        } else if (ends(".ssm.group_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ssm_group_count)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ssm_group_count));
            }
        } else if (ends(".ssm.time_step_rank") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ssm_dt_rank)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ssm_dt_rank));
            }
        } else if (ends(".ssm.inner_size") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ssm_inner_size)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ssm_inner_size));
            }
        } else if (ends(".full_attention_interval") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.full_attn_interval)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.full_attn_interval));
            }
        } else if (ends(".attention.recurrent_layers") && vt == GV_ARR) {
            std::vector<uint64_t> tmp;

            if (!read_u64_arr(tmp)) {
                return false;
            }

            cfg.is_recr.resize(tmp.size());
            for (size_t j = 0; j < tmp.size(); j++) {
                cfg.is_recr[j] = tmp[j] ? 1u : 0u;
            }

            if (kv_log) {
                kv_log->push_back(key + " = <bool[" + std::to_string(tmp.size()) + "]>");
            }
        } else if (ends(".attention.indexer.head_count") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.indexer_n_head)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.indexer_n_head));
            }
        } else if (ends(".attention.indexer.key_length") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.indexer_head_size)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.indexer_head_size));
            }
        } else if (ends(".attention.indexer.top_k") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.indexer_top_k)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.indexer_top_k));
            }
        } else if (ends(".attention.compress_ratios") && vt == GV_ARR) {
            if (!read_u32_arr(cfg.compress_ratios)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = <u32[" + std::to_string(cfg.compress_ratios.size()) +
                                  "]>");
            }
        } else if (ends(".ple.layers") && vt == GV_ARR) {
            if (!read_u32_arr(cfg.ple_layers)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = <u32[" + std::to_string(cfg.ple_layers.size()) + "]>");
            }
        } else if (ends(".ple.ngram_size") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ple_ngram_size)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ple_ngram_size));
            }
        } else if (ends(".ple.heads_per_ngram") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ple_heads_per_ngram)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ple_heads_per_ngram));
            }
        } else if (ends(".ple.conv_kernel") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ple_conv_kernel)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ple_conv_kernel));
            }
        } else if (ends(".ple.eos_token_id") && is_int_vt(vt)) {
            uint32_t v = 0;
            if (!read_u32_val(vt, v)) {
                return false;
            }

            cfg.ple_eos_token_id = (int32_t)v;

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(v));
            }
        } else if (ends(".ple.image_token_id") && is_int_vt(vt)) {
            uint32_t v = 0;
            if (!read_u32_val(vt, v)) {
                return false;
            }

            cfg.ple_image_token_id = (int32_t)v;

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(v));
            }
        } else if (ends(".embedding_length_per_layer_input") && is_int_vt(vt)) {
            if (!read_u32_val(vt, cfg.ple_head_dim)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = " + std::to_string(cfg.ple_head_dim));
            }
        } else if ((ends(".ple.layer_multipliers") || ends(".ple.head_offsets") ||
                    ends(".ple.head_vocab_sizes")) &&
                   vt == GV_ARR) {
            std::vector<uint64_t> &dst = ends(".ple.layer_multipliers") ? cfg.ple_layer_multipliers
                                         : ends(".ple.head_offsets")    ? cfg.ple_head_offsets
                                                                        : cfg.ple_head_vocab_sizes;

            if (!read_u64_arr(dst)) {
                return false;
            }

            if (kv_log) {
                kv_log->push_back(key + " = <u64[" + std::to_string(dst.size()) + "]>");
            }
        } else if (key == "tokenizer.ggml.bos_token_id" && is_int_vt(vt)) {
            uint32_t v = 0;
            if (!read_u32_val(vt, v)) {
                return false;
            }

            cfg.bos_id = (int32_t)v;
        } else if (key == "tokenizer.ggml.eos_token_id" && is_int_vt(vt)) {
            uint32_t v = 0;
            if (!read_u32_val(vt, v)) {
                return false;
            }

            cfg.eos_id = (int32_t)v;
        } else if (key == "tokenizer.ggml.tokens" && vt == GV_ARR) {
            uint32_t et = 0;

            uint64_t n = 0;
            if (!fr.read_pod(et) || !fr.read_pod(n) || et != GV_STR) {
                return false;
            }

            tok.vocab.resize((size_t)n);
            for (uint64_t j = 0; j < n; j++) {
                if (!fr.read_str(tok.vocab[(size_t)j])) {
                    return false;
                }
            }
            cfg.vocab_size = (uint32_t)n;
        } else if (key == "tokenizer.ggml.merges" && vt == GV_ARR) {
            uint32_t et = 0;

            uint64_t n = 0;
            if (!fr.read_pod(et) || !fr.read_pod(n) || et != GV_STR) {
                return false;
            }

            tok.merge_rank.reserve((size_t)n * 2);
            std::string m;
            for (uint64_t j = 0; j < n; j++) {
                if (!fr.read_str(m)) {
                    return false;
                }

                tok.merge_rank[m] = (int)j;
            }
        } else if (kv_log && key.compare(0, 10, "tokenizer.") != 0) {
            std::string summary;

            if (!read_gguf_val_summary(fr, vt, summary)) {
                return false;
            }

            kv_log->push_back(key + " = " + summary);
        } else {
            if (!skip_gguf_val(fr, vt)) {
                return false;
            }
        }
    }

    std::vector<TensorInfo> shard_tensors;
    shard_tensors.reserve((size_t)n_tensors);
    for (uint64_t i = 0; i < n_tensors; i++) {
        TensorInfo ti;

        if (!fr.read_str(ti.name) || !fr.read_pod(ti.ndims) || ti.ndims > 4) {
            return false;
        }

        for (uint32_t d = 0; d < ti.ndims; d++) {
            if (!fr.read_pod(ti.dims[d])) {
                return false;
            }
        }

        if (!fr.read_pod(ti.type) || !fr.read_pod(ti.offset)) {
            return false;
        }

        ti.shard_idx = shard_idx;
        shard_tensors.push_back(std::move(ti));
    }

    uint64_t pos = fr.tell();
    uint64_t a = alignment ? alignment : 32;
    uint64_t data_off = (pos + a - 1) & ~(a - 1);
    for (auto &ti : shard_tensors) {
        ti.abs_offset = data_off + ti.offset;
        tensors[ti.name] = std::move(ti);
    }

    if (load_meta) {
        if (cfg.nextn_predict_layers > 0 && cfg.n_layers > cfg.nextn_predict_layers) {
            cfg.n_layers -= cfg.nextn_predict_layers;
        }

        if (!cfg.n_kv_heads) {
            cfg.n_kv_heads = cfg.n_heads;
        }

        if (!cfg.head_dim) {
            cfg.head_dim = cfg.n_heads ? (cfg.n_embd / cfg.n_heads) : 0;
        }

        if (!cfg.rope_dim) {
            cfg.rope_dim = cfg.head_dim;
        }

        cfg.q_dim = cfg.n_heads * cfg.head_dim;
        cfg.kv_dim = cfg.n_kv_heads * cfg.head_dim;

        if (cfg.arch == "qwen4exp" && cfg.is_recr.size() < cfg.n_layers) {
            cfg.is_recr.resize(cfg.n_layers);
            uint32_t iv = cfg.full_attn_interval ? cfg.full_attn_interval : 4u;
            for (uint32_t i = 0; i < cfg.n_layers; i++) {
                cfg.is_recr[i] = ((i + 1u) % iv != 0u) ? 1u : 0u;
            }
        }

        tok.build_maps(cfg);

        if (cfg.eos_id < 0 && cfg.ple_eos_token_id > 0) {
            cfg.eos_id = cfg.ple_eos_token_id;
        }

        if (cfg.eos_id < 0 && cfg.im_end_id >= 0) {
            cfg.eos_id = cfg.im_end_id;
        }

        return cfg.n_layers > 0 && cfg.n_embd > 0 && cfg.n_heads > 0;
    }

    return true;
}

/* Detect `-00001-of-00002.gguf` split pattern and open ALL shards into `shards`. */
static bool open_gguf_shards(const std::string &path, std::vector<FileReader> &shards,
                             ModelConfig &cfg, Tokenizer &tok,
                             std::unordered_map<std::string, TensorInfo> &tensors,
                             std::vector<std::string> *kv_log)
{
    std::vector<std::string> paths;
    /* Check suffix `-DDDDD-of-DDDDD.gguf` (20 chars before end) */
    bool is_split = false;
    uint32_t split_cnt = 1;
    std::string prefix;

    if (path.size() > 20) {
        size_t p = path.size() - 20;
        std::string suf = path.substr(p);

        auto is_d = [](char c) { return c >= '0' && c <= '9'; };
        if (suf[0] == '-' && is_d(suf[1]) && is_d(suf[2]) && is_d(suf[3]) && is_d(suf[4]) &&
            is_d(suf[5]) && suf[6] == '-' && (suf[7] == 'o' || suf[7] == 'O') &&
            (suf[8] == 'f' || suf[8] == 'F') && suf[9] == '-' && is_d(suf[10]) && is_d(suf[11]) &&
            is_d(suf[12]) && is_d(suf[13]) && is_d(suf[14]) && suf[15] == '.' &&
            (suf[16] == 'g' || suf[16] == 'G') && (suf[17] == 'g' || suf[17] == 'G') &&
            (suf[18] == 'u' || suf[18] == 'U') && (suf[19] == 'f' || suf[19] == 'F')) {
            split_cnt = (uint32_t)atoi(suf.substr(10, 5).c_str());
            if (split_cnt >= 2 && split_cnt <= 64) {
                is_split = true;
                prefix = path.substr(0, p);
            }
        }
    }

    if (is_split) {
        for (uint32_t s = 1; s <= split_cnt; s++) {
            char tail[32];
            snprintf(tail, sizeof tail, "-%05u-of-%05u.gguf", s, split_cnt);
            paths.push_back(prefix + tail);
        }
    } else {
        paths.push_back(path);
    }

    shards.resize(paths.size());
    uint16_t meta_split_cnt = 0;
    uint64_t total_bytes = 0;
    for (size_t s = 0; s < paths.size(); s++) {
        if (!shards[s].open(paths[s].c_str())) {
            log_printf("petrallm: cannot open shard %u/%u: %s (err %lu)\n", (unsigned)(s + 1),
                       (unsigned)paths.size(), paths[s].c_str(), GetLastError());
            for (auto &f : shards) {
                f.close();
            }
            return false;
        }

        total_bytes += shards[s].fsize;

        if (!parse_gguf_shard(shards[s], (uint32_t)s, s == 0, cfg, tok, tensors,
                              s == 0 ? kv_log : nullptr, &meta_split_cnt)) {
            log_printf("petrallm: invalid or unsupported GGUF header in %s\n", paths[s].c_str());
            for (auto &f : shards) {
                f.close();
            }
            return false;
        }
    }

    if (paths.size() > 1) {
        log_printf("petrallm: opened %u split GGUF shards (%.2f GB total, %zu tensors)\n",
                   (unsigned)paths.size(), (double)total_bytes / (1024.0 * 1024.0 * 1024.0),
                   tensors.size());
    }

    return true;
}

static void dump_gguf_inspect(const ModelConfig &cfg,
                              const std::unordered_map<std::string, TensorInfo> &tensors,
                              const std::vector<std::string> &kv_log)
{
    log_printf("\n=== GGUF INSPECT: %s (arch=%s) ===\n",
               cfg.name.empty() ? "GGUF" : cfg.name.c_str(), cfg.arch.c_str());
    log_printf("-- Metadata (%zu keys) --\n", kv_log.size());
    for (const auto &line : kv_log) {
        log_printf("  %s\n", line.c_str());
    }

    std::unordered_map<uint32_t, std::pair<uint32_t, uint64_t>> qstats;
    std::vector<const TensorInfo *> sample;
    char last_pfx[32];
    snprintf(last_pfx, sizeof last_pfx, "blk.%u.", cfg.n_layers ? (cfg.n_layers - 1) : 0);
    for (const auto &kv : tensors) {
        const auto &t = kv.second;
        qstats[t.type].first++;
        qstats[t.type].second += t.nbytes();

        if (t.name.compare(0, 4, "blk.") != 0 || t.name.compare(0, 6, "blk.0.") == 0 ||
            t.name.compare(0, 6, "blk.1.") == 0 || t.name.compare(0, 6, "blk.2.") == 0 ||
            t.name.compare(0, 6, "blk.3.") == 0 ||
            t.name.compare(0, strlen(last_pfx), last_pfx) == 0) {
            sample.push_back(&t);
        }
    }
    std::sort(sample.begin(), sample.end(),
              [](const TensorInfo *a, const TensorInfo *b) { return a->name < b->name; });
    log_printf("-- Quantization Breakdown (%zu tensors) --\n", tensors.size());
    for (const auto &qs : qstats) {
        log_printf("  type %2u (%-8s): %4u tensors, %.1f MB\n", qs.first, ggml_type_name(qs.first),
                   qs.second.first, (double)qs.second.second / (1024.0 * 1024.0));
    }
    log_printf("-- Sample Tensors (globals + blk.0..3 + blk.%u) --\n",
               cfg.n_layers ? (cfg.n_layers - 1) : 0);
    for (const TensorInfo *t : sample) {
        log_printf("  [s%u] %-42s %-7s [", t->shard_idx + 1, t->name.c_str(),
                   ggml_type_name(t->type));
        for (uint32_t d = 0; d < t->ndims; d++) {
            log_printf("%s%llu", d ? "," : "", (unsigned long long)t->dims[d]);
        }
        log_printf("]\n");
    }
}
