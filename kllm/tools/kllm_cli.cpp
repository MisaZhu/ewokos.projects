// kllm CLI: GGUF inference on the KUDA backend.
//
//   kllm <model.gguf> --prompt "..." [--tokens N] [--ctx N] [--temp F]
//        [--top-k N] [--top-p F] [--seed N] [--raw] [--ignore-eos]
//        [--cubin PATH] [--backend kuda|cpu] [--show-tokens]
//   kllm --stdin-gguf BYTES --prompt "..." [options] < model.gguf
//
// Dense llama/qwen/gemma checkpoints take the DenseEngine path; the qwen4exp
// hybrid (MoE + DeltaNet + QSA + hyper-connections + PLE) takes the legacy
// Engine path with its expert pool and paged KV cache.  Both are one-shot
// generation: the prompt is rendered through the model's chat template unless
// --raw is given, prefilled token by token with the output head skipped, and
// the reply decoded greedily or sampled from the final logits.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#if !defined(__ewokos__)
extern "C" {
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
}
#endif
#include <unistd.h>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>

#include "kllm/backend.hpp"
#include "kllm/dense.hpp"
#include "kllm/engine.hpp"
#include "kllm/gguf.hpp"
#include "kllm/sampler.hpp"
#include "kllm/tokenizer.hpp"
#include "kllm/quant.hpp"

using namespace kllm;

namespace {

double now_ms() {
  return static_cast<double>(
             std::chrono::duration_cast<std::chrono::microseconds>(
                 std::chrono::steady_clock::now().time_since_epoch())
                 .count()) /
         1000.0;
}

std::vector<uint32_t> find_stop_ids(const Tokenizer& tk) {
  std::vector<uint32_t> stops;
  stops.push_back(tk.eos_id());
  const char* names[] = {"<|eot_id|>", "<|end_of_text|>", "<|im_end|>", "<|endoftext|>",
                         "<eos>", "<turn|>", "<|tool_response>"};
  for (const char* s : names) {
    const int32_t id = tk.token_id(s);
    if (id >= 0) stops.push_back(static_cast<uint32_t>(id));
  }
  std::sort(stops.begin(), stops.end());
  stops.erase(std::unique(stops.begin(), stops.end()), stops.end());
  return stops;
}

std::string render_prompt(ModelArch arch, const Tokenizer& tk, const std::string& system_prompt,
                          const std::string& prompt) {
  if (arch == ModelArch::Qwen3) {
    return "<|im_start|>system\n" + system_prompt +
           "<|im_end|>\n<|im_start|>user\n" + prompt +
           "<|im_end|>\n<|im_start|>assistant\n";
  }
  if (arch == ModelArch::Gemma4) {
    // encode() prepends <bos> (tokenizer.ggml.add_bos_token is true).
    return "<|turn>system\n" + system_prompt +
           "<turn|>\n<|turn>user\n" + prompt + "<turn|>\n<|turn>model\n";
  }
  return (tk.adds_bos() ? std::string() : std::string("<|begin_of_text|>")) +
         "<|start_header_id|>system<|end_header_id|>\n\n" + system_prompt +
         "<|eot_id|><|start_header_id|>user<|end_header_id|>\n\n" + prompt +
         "<|eot_id|><|start_header_id|>assistant<|end_header_id|>\n\n";
}

bool is_stop(uint32_t id, const std::vector<uint32_t>& stops) {
  for (uint32_t s : stops) {
    if (s == id) return true;
  }
  return false;
}

bool file_exists(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fclose(f);
  return true;
}

uint32_t argmax_host(const float* v, uint32_t n) {
  uint32_t best = 0;
  for (uint32_t i = 1; i < n; ++i) {
    if (v[i] > v[best]) best = i;
  }
  return best;
}

// EwokOS strtoull does not report overflow. Reserve zero for "not supplied".
static size_t stdin_gguf_size(const char* s) {
  size_t size = 0;
  for (; *s; ++s) {
    if (*s < '0' || *s > '9') return 0;
    const size_t digit = *s - '0';
    if (size > (static_cast<size_t>(PTRDIFF_MAX) - digit) / 10) return 0;
    size = size * 10 + digit;
  }
  return size >= 24 ? size : 0;  // GGUF v3 fixed header
}

static bool read_stdin_gguf(uint8_t* data, size_t size) {
  // Stop at the declared byte count. An SSH sender may keep the pipe open.
  size_t off = 0;
  while (off < size) {
    const ssize_t n = ::read(0, data + off, std::min<size_t>(size - off, 65536));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      std::fprintf(stderr, "kllm: stdin read stopped at %zu of %zu bytes\n", off, size);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  uint32_t version;
  std::memcpy(&version, data + 4, sizeof(version));
  if (std::memcmp(data, "GGUF", 4) != 0 || version != 3) {
    std::fprintf(stderr, "kllm: expected a GGUF v3 file on stdin\n");
    return false;
  }
  return true;
}

static float h_e2m1_val(int code) {
  static const float mag[8] = {0.f, 0.5f, 1.f, 1.5f, 2.f, 3.f, 4.f, 6.f};
  float v = mag[code & 7];
  return (code & 8) ? -v : v;
}
static uint32_t h_e2m1_enc(float v) {
  float a = std::fabs(v);
  uint32_t sg = (v < 0.0f) ? 8u : 0u;
  uint32_t ms = 0u;
  if (a >= 0.25f) ms = 1u;
  if (a >= 0.75f) ms = 2u;
  uint32_t u;
  std::memcpy(&u, &a, 4);
  u += 0x00200000u;
  int mbig = (int)(u >> 22) - 252;
  uint32_t mb = (uint32_t)((mbig > 7) ? 7 : mbig);
  uint32_t mag = (a >= 1.0f) ? mb : ms;
  return sg | (mag & 7u);
}
static float h_ue4m3_val(uint32_t b) {
  b &= 0x7fu;
  uint32_t e = b >> 3, m = b & 7u;
  if (e == 0u) return (float)m * (1.0f / 512.0f);
  uint32_t bits = ((e + 120u) << 23) | (m << 20);
  float v;
  std::memcpy(&v, &bits, 4);
  return v;
}
static uint32_t h_ue4m3_enc(float s) {
  if (!(s > 0.0f)) return 0u;
  if (s > 448.0f) return 0x7eu;
  if (s < 0.015625f) {
    int m = (int)std::lround(s * 512.0f);
    if (m < 0) m = 0;
    if (m > 7) m = 7;
    return (uint32_t)m;
  }
  uint32_t u;
  std::memcpy(&u, &s, 4);
  u += 0x00080000u;
  uint32_t code = (u >> 20) - 0x3c0u;
  return (code > 0x7eu) ? 0x7eu : code;
}

#if !defined(__ewokos__)
static bool recv_exact(int fd, void* dst, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(dst);
  while (n > 0) {
    ssize_t r = ::recv(fd, p, n, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

static int connect_tcp(const std::string& host, int port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    std::fprintf(stderr, "kllm: socket failed\n");
    return -1;
  }
  struct sockaddr_in a;
  std::memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) <= 0) {
    std::fprintf(stderr, "kllm: bad fetch host %s\n", host.c_str());
    ::close(fd);
    return -1;
  }
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) != 0) {
    std::fprintf(stderr, "kllm: fetch connect failed\n");
    ::close(fd);
    return -1;
  }
  return fd;
}

// Streams a model image from a TCP server: an 8-byte little-endian size header
// followed by the payload. The server pauses briefly after the header so the
// client can allocate the destination buffer before the payload starts.
static uint8_t* fetch_model_to_memory(const std::string& addr, uint64_t* out_size) {
  const size_t colon = addr.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= addr.size()) {
    std::fprintf(stderr, "kllm: --fetch expects host:port\n");
    return nullptr;
  }
  const std::string host = addr.substr(0, colon);
  const int port = std::atoi(addr.substr(colon + 1).c_str());
  if (port <= 0 || port > 65535) {
    std::fprintf(stderr, "kllm: bad fetch port\n");
    return nullptr;
  }
  int ufd = ::socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in ub;
  std::memset(&ub, 0, sizeof(ub));
  ub.sin_family = AF_INET;
  ub.sin_port = htons(19999);
  if (ufd < 0 || ::bind(ufd, reinterpret_cast<struct sockaddr*>(&ub), sizeof(ub)) != 0) {
    std::fprintf(stderr, "kllm: fetch UDP bind failed\n");
    if (ufd >= 0) ::close(ufd);
    return nullptr;
  }
  struct sockaddr_in srv;
  std::memset(&srv, 0, sizeof(srv));
  srv.sin_family = AF_INET;
  srv.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &srv.sin_addr) <= 0) {
    std::fprintf(stderr, "kllm: bad fetch host\n");
    ::close(ufd);
    return nullptr;
  }
  {
    struct timeval tv;
    tv.tv_sec = 20;
    tv.tv_usec = 0;
    (void)::setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }
  uint8_t ctrl[32];
  uint64_t size = 0;
  bool got_size = false;
  for (int attempt = 0; attempt < 5 && !got_size; ++attempt) {
    (void)::sendto(ufd, "KLLMHELO", 8, 0,
                   reinterpret_cast<struct sockaddr*>(&srv), sizeof(srv));
    const ssize_t n = ::recvfrom(ufd, ctrl, sizeof(ctrl), 0, nullptr, nullptr);
    if (n >= 16 && std::memcmp(ctrl, "KLLMSIZE", 8) == 0) {
      std::memcpy(&size, ctrl + 8, 8);
      got_size = true;
    }
  }
  if (!got_size) {
    std::fprintf(stderr, "kllm: fetch control timeout\n");
    ::close(ufd);
    return nullptr;
  }
  if (size == 0 || size > (32ull << 30)) {
    std::fprintf(stderr, "kllm: fetch size out of range\n");
    ::close(ufd);
    return nullptr;
  }
  bool got_ack = false;
  for (int attempt = 0; attempt < 5 && !got_ack; ++attempt) {
    (void)::sendto(ufd, "KLLMGO!!", 8, 0,
                   reinterpret_cast<struct sockaddr*>(&srv), sizeof(srv));
    for (int wait = 0; wait < 4 && !got_ack; ++wait) {
      const ssize_t n = ::recvfrom(ufd, ctrl, sizeof(ctrl), 0, nullptr, nullptr);
      if (n >= 8 && std::memcmp(ctrl, "KLLMACK!", 8) == 0) {
        got_ack = true;
      } else if (n >= 8 && std::memcmp(ctrl, "KLLMWARM", 8) == 0) {
        (void)::sendto(ufd, "KLLMWRM!", 8, 0,
                       reinterpret_cast<struct sockaddr*>(&srv), sizeof(srv));
      }
    }
  }
  if (!got_ack) {
    std::fprintf(stderr, "kllm: fetch go ack timeout\n");
    ::close(ufd);
    return nullptr;
  }
  const uint64_t chunk = 1400;
  const uint64_t blocks = (size + chunk - 1) / chunk;
  std::vector<uint8_t> got((blocks + 7) / 8, 0);
  ::usleep(200000);
  uint8_t* data = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(size)));
  if (data == nullptr) {
    std::fprintf(stderr, "kllm: fetch alloc %llu MiB failed\n",
                 static_cast<unsigned long long>(size >> 20));
    ::close(ufd);
    return nullptr;
  }
  std::fprintf(stderr, "fetch: allocated %llu MiB, receiving UDP\n",
               static_cast<unsigned long long>(size >> 20));
  std::fflush(stderr);
  const double t0 = now_ms();
  uint64_t got_bytes = 0, last = 0, have = 0;
  uint8_t pkt[1500];
  while (have < blocks) {
    const ssize_t n = ::recvfrom(ufd, pkt, sizeof(pkt), 0, nullptr, nullptr);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n < 8) continue;
    uint32_t idx = 0, magic = 0;
    std::memcpy(&idx, pkt, 4);
    std::memcpy(&magic, pkt + 4, 4);
    if (magic != 0x47475546u || idx >= blocks) continue;
    if (got[idx >> 3] & (1u << (idx & 7))) continue;
    const uint64_t off = static_cast<uint64_t>(idx) * chunk;
    const size_t len = static_cast<size_t>(std::min<uint64_t>(chunk, size - off));
    if (static_cast<size_t>(n) < 8 + len) continue;
    std::memcpy(data + off, pkt + 8, len);
    got[idx >> 3] |= static_cast<uint8_t>(1u << (idx & 7));
    have++;
    got_bytes += len;
    if (got_bytes - last >= (64ull << 20) || have == blocks) {
      const double dt = now_ms() - t0;
      std::printf("fetch: %llu / %llu MiB in %.1f s (%.1f MiB/s)\n",
                  static_cast<unsigned long long>(got_bytes >> 20),
                  static_cast<unsigned long long>(size >> 20),
                  dt / 1000.0,
                  dt > 0.0 ? (static_cast<double>(got_bytes) / 1048576.0) / (dt / 1000.0) : 0.0);
      std::fflush(stdout);
      last = got_bytes;
    }
  }
  ::close(ufd);
  if (have != blocks) {
    std::fprintf(stderr, "kllm: fetch missing %llu/%llu blocks\n",
                 static_cast<unsigned long long>(blocks - have),
                 static_cast<unsigned long long>(blocks));
    std::free(data);
    return nullptr;
  }
  *out_size = size;
  return data;
}
#endif  // !defined(__ewokos__)

struct LegacyOptions {
  uint64_t cache_bytes = 4ull << 30;
  std::string pool_config;
  std::string pack_path;
  uint32_t kv_pool_blocks = 8192;
#if defined(__ewokos__)
  // EwokOS sdfsd serialises NVMe commands behind one BSP lock; a few workers
  // hide the VFS/ext3 round trip without piling up on that lock.
  int prefetch_depth = 4;
#else
  int prefetch_depth = 32;
#endif
  bool preload = false;
  bool profile = false;
  bool host_route = false;
  bool ple_cache = true;
  bool pack_routed = false;
};

int run_qwen4(const std::vector<std::string>& shards, const Tokenizer& tk,
              std::string prompt, const std::string& system_prompt, bool raw,
              int max_tokens, uint32_t ctx, bool ignore_eos, bool show_tokens, bool quiet,
              const SamplerConfig& scfg, const std::string& backend_name,
              const std::string& cubin_path, const LegacyOptions& lopt) {
  std::printf("loading %s ...\n", shards[0].c_str());
  std::fflush(stdout);
  const double t_load = now_ms();

  EngineOptions eopt;
  eopt.n_ctx = ctx;
  eopt.expert_cache_bytes = lopt.cache_bytes;
  eopt.pool_config_path = lopt.pool_config;
  eopt.expert_pack_path = lopt.pack_path;
  eopt.kv_pool_blocks = lopt.kv_pool_blocks;
  eopt.prefetch_depth = lopt.prefetch_depth;
  eopt.preload_experts = lopt.preload;
  eopt.ple_cache = lopt.ple_cache;
  eopt.profile = lopt.profile;
  eopt.device_route_off = true;
  if (const char* v = std::getenv("KLLM_PREWARM_DEPTH")) eopt.prewarm_depth = std::atoi(v);
  if (const char* v = std::getenv("KLLM_PREWARM_MIN_PROB")) eopt.prewarm_min_prob = std::atof(v);
  if (const char* te = std::getenv("KLLM_TRACE")) {
    if (*te && std::strcmp(te, "0") != 0) {
      eopt.trace = [](uint32_t il, const char* tag, const float* v, size_t n) {
        double sum = 0.0, sq = 0.0;
        float mn = v[0], mx = v[0];
        for (size_t i = 0; i < n; ++i) {
          const double d = v[i];
          sum += d;
          sq += d * d;
          if (v[i] < mn) mn = v[i];
          if (v[i] > mx) mx = v[i];
        }
        std::fprintf(stderr, "TRACE il=%u %s n=%zu sum=%.7g sq=%.7g min=%.7g max=%.7g v0=%.7g v1=%.7g v2=%.7g v3=%.7g\n",
                     il, tag, n, sum, sq, mn, mx,
                     n > 0 ? (double)v[0] : 0.0, n > 1 ? (double)v[1] : 0.0,
                     n > 2 ? (double)v[2] : 0.0, n > 3 ? (double)v[3] : 0.0);
      };
    }
  }

  std::unique_ptr<Backend> be;
  if (backend_name == "kuda") be = make_kuda_backend(cubin_path.c_str());
  else if (backend_name == "musa") be = make_musa_backend();
  else be = make_cpu_backend();
  if (!be) {
    std::fprintf(stderr, "kllm: backend '%s' unavailable\n", backend_name.c_str());
    return 1;
  }

  if (be->supports_shared_pool()) eopt.pool_slot_bytes = 64ull << 20;
  eopt.pack_routed_q4 = lopt.pack_routed;
  const double t_eng = now_ms();
  Engine engine(shards, eopt);
  const auto m0 = engine.memory();
  std::printf("model: qwen4exp %u layers, embd %u, hc %u, vocab %u, ctx %u | "
              "resident %.3f GiB excl %.3f GiB, pool %.3f GiB, kv %.3f GiB\n",
              engine.n_layer(), engine.n_embd(), engine.hc(), engine.n_vocab(), engine.n_ctx(),
              m0.resident_bytes / 1073741824.0, m0.expert_bytes / 1073741824.0,
              m0.pool_capacity_bytes / 1073741824.0, m0.kv_bytes / 1073741824.0);
  std::printf("device: %s\n", be->describe().c_str());
  {
    uint64_t free_b = 0, total_b = 0;
    be->memory_info(&free_b, &total_b);
    if (total_b) {
      std::printf("memory: %.1f / %.1f MiB free\n", free_b / 1048576.0, total_b / 1048576.0);
    }
  }
  std::printf("engine opened in %.1f ms\n", now_ms() - t_eng);
  std::fflush(stdout);

  engine.pin_expert_storage(*be);
  if (lopt.preload) {
    const double p0 = now_ms();
    const uint64_t placed = engine.preload_experts();
    std::printf("preloaded %llu experts in %.1f ms\n",
                static_cast<unsigned long long>(placed), now_ms() - p0);
    engine.build_route_table(*be);
  }
  engine.wait_ple_cache();
  std::printf("ready in %.1f ms (device router %s)\n", now_ms() - t_load,
              engine.device_routed() ? "on" : "off");
  std::fflush(stdout);

  if (prompt.empty()) {
    char buf[4096];
    std::printf("> ");
    std::fflush(stdout);
    if (!std::fgets(buf, sizeof(buf), stdin)) return 0;
    size_t n = std::strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    prompt = buf;
  }

  std::string text;
  if (raw) {
    text = prompt;
  } else {
    text = render_prompt(ModelArch::Qwen3, tk, system_prompt, prompt);
  }
  std::vector<uint32_t> ids = tk.encode(text);
  if (ids.empty()) {
    std::fprintf(stderr, "kllm: prompt produced no tokens\n");
    return 2;
  }
  if (ids.size() + static_cast<size_t>(max_tokens) + 1 > engine.n_ctx()) {
    std::fprintf(stderr, "kllm: prompt (%zu tokens) + %d exceeds ctx %u\n", ids.size(),
                 max_tokens, engine.n_ctx());
    return 2;
  }
  if (show_tokens) {
    std::printf("[%zu prompt tokens]", ids.size());
    for (uint32_t id : ids) std::printf(" %u", id);
    std::printf("\n");
  }
  std::printf("prompt tokens: %zu\n", ids.size());
  std::fflush(stdout);

  const std::vector<uint32_t> stops = find_stop_ids(tk);
  const bool greedy = scfg.temp == 0.0f;
  Sampler sampler(scfg);
  std::vector<float> logits(engine.n_vocab());
  std::vector<uint32_t> history;
  history.reserve(ids.size() + static_cast<size_t>(max_tokens));

  const char* mtp_env = std::getenv("KLLM_MTP_K");
  const int mtp_k = mtp_env ? std::atoi(mtp_env) : 0;
  std::vector<uint32_t> mtp_seq;
  std::vector<std::vector<float>> mtp_hid;
  std::vector<std::vector<uint32_t>> mtp_top5;
  if (mtp_k > 0) {
    engine.enable_mtp();
    if (!engine.mtp()) {
      std::fprintf(stderr, "kllm: KLLM_MTP_K set but model has no nextn block\n");
      return 2;
    }
  }
  auto mtp_record = [&](uint32_t tok, std::vector<uint32_t> top5) {
    if (mtp_k <= 0) return;
    mtp_seq.push_back(tok);
    const std::vector<float>& r = engine.residual();
    mtp_hid.emplace_back(r.begin(), r.end());
    mtp_top5.push_back(std::move(top5));
  };
  auto top5_of = [&](const float* lg) {
    std::vector<uint32_t> t5;
    if (mtp_k <= 0) return t5;
    const uint32_t nv = engine.n_vocab();
    uint32_t idx[5] = {0, 0, 0, 0, 0};
    float val[5] = {-1e30f, -1e30f, -1e30f, -1e30f, -1e30f};
    for (uint32_t i = 0; i < nv; ++i) {
      const float v = lg[i];
      if (v > val[4]) {
        uint32_t p = 4;
        while (p > 0 && v > val[p - 1]) {
          val[p] = val[p - 1];
          idx[p] = idx[p - 1];
          --p;
        }
        val[p] = v;
        idx[p] = i;
      }
    }
    for (int i = 0; i < 5; ++i) t5.push_back(idx[i]);
    return t5;
  };

  const bool v3_early = ids.size() == 1 && be->supports_routed_q4_gateup() &&
                        std::getenv("KLLM_NO_Q4_HYBRID") == nullptr;
  if (v3_early) engine.enable_routed_q4_gpu(*be);
  const double t_pre0 = now_ms();
  uint32_t next = 0;
  for (size_t i = 0; i < ids.size(); ++i) {
    const bool last = i + 1 == ids.size();
    engine.set_head_enabled(last);
    if (last && greedy) next = engine.decode_argmax(*be, ids[i]);
    else engine.decode(*be, ids[i], last ? logits.data() : nullptr);
    history.push_back(ids[i]);
    mtp_record(ids[i], {});
  }
  engine.set_head_enabled(true);
  if (!greedy) next = sampler.sample(logits.data(), engine.n_vocab(), history);
  if (next >= engine.n_vocab()) {
    std::fprintf(stderr, "kllm: invalid token after prefill: %u\n", next);
    return 1;
  }
  const double prefill_ms = now_ms() - t_pre0;
  if (!be->musa_v3_ready() && be->supports_routed_q4_gateup() &&
      std::getenv("KLLM_NO_Q4_HYBRID") == nullptr)
    engine.enable_routed_q4_gpu(*be);
  engine.setup_mtp_v3(*be);

  be->warmup_gpu();
  const EngineStats st_pre = engine.stats();
  const bool tok_times = std::getenv("KLLM_TOK_TIMES") != nullptr;
  std::vector<double> tok_step_ms, tok_elapsed_ms;
  std::vector<uint32_t> out_ids;
  const bool mtp_spec = std::getenv("KLLM_MTP_SPEC") != nullptr && mtp_k > 0 && engine.mtp();
  const double t_dec0 = now_ms();
  if (mtp_spec) {
    MtpBlock* mtp = engine.mtp();
    const uint32_t K = static_cast<uint32_t>(mtp_k);
    const uint32_t hc_dim = engine.hc() * engine.n_embd();
    std::vector<float> h_prev(hc_dim, 0.0f), h_cur(hc_dim), h_next(hc_dim);
    std::vector<std::vector<float>> h_acc;  // trunk hidden after each accepted token this step
    std::vector<uint32_t> draft(K);
    mtp->reset();
    // Catch the MTP block up over the prompt using the recorded trunk hidden.
    for (size_t i = 0; i < ids.size(); ++i) {
      const float* hp = (i == 0) ? h_prev.data() : mtp_hid[i - 1].data();
      mtp->step(*be, ids[i], hp, static_cast<uint32_t>(i), h_next.data());
    }
    { const auto& r = engine.residual(); std::copy(r.begin(), r.end(), h_prev.begin()); }
    uint64_t n_draft = 0, n_accept = 0, n_steps = 0;
    static const bool mtp_batch = std::getenv("KLLM_MTP_BATCH") != nullptr;
    static const bool mtiming = std::getenv("KLLM_MTP_TIMING") != nullptr;
    double tm_dec = 0, tm_draft = 0, tm_save = 0, tm_verify = 0, tm_accept = 0,
           tm_restore = 0, tm_replay = 0, tm_catchup = 0;
    auto add_t = [](double& acc, double t0) { acc += now_ms() - t0; };
    while (static_cast<int>(out_ids.size()) < max_tokens) {
      if (!ignore_eos && is_stop(next, stops)) break;
      if (engine.pos() + (mtp_batch ? 4u : 1u) >= engine.n_ctx()) break;
      out_ids.push_back(next);
      history.push_back(next);
      if (!quiet) { std::vector<uint32_t> one{next}; std::fputs(tk.decode(one).c_str(), stdout); std::fflush(stdout); }
      // In batched mode `next` is folded into the verify batch [next, d0..d(KD-1)]
      // so no separate single-token decode(next) runs per step.
      const uint32_t KD = mtp_batch ? (K > 3u ? 3u : K) : K;
      double t_ph = now_ms();
      uint32_t ref = 0;
      if (!mtp_batch) {
        engine.decode(*be, next, logits.data());
        if (mtiming) add_t(tm_dec, t_ph);
        ref = top5_of(logits.data())[0];
        const auto& r = engine.residual(); std::copy(r.begin(), r.end(), h_cur.begin());
      }
      // Draft KD tokens chained from the MTP block.
      const uint32_t p = mtp_batch ? engine.pos() : (engine.pos() - 1);
      t_ph = now_ms();
      draft[0] = mtp->step(*be, next, h_prev.data(), p, h_next.data());
      const uint32_t base = mtp->n_kv();  // real catch-up point, before chaining
      std::vector<float> mh = h_next;
      for (uint32_t i = 1; i < KD; ++i) {
        if (p + i >= engine.n_ctx()) { draft[i] = mtp_batch ? next : ref; break; }
        draft[i] = mtp->step(*be, draft[i - 1], mh.data(), p + i, h_next.data());
        mh = h_next;
      }
      if (mtiming) add_t(tm_draft, t_ph);
      n_draft += KD;
      if (std::getenv("KLLM_VFY_SELFTEST") && p <= 2) {
        Engine::VerifySnapshot st1;
        engine.save_verify_state(st1);
        std::vector<float> l1(engine.n_vocab()), l2(engine.n_vocab());
        engine.decode(*be, draft[0], l1.data());
        engine.restore_verify_state(st1);
        engine.decode(*be, draft[0], l2.data());
        double md = 0.0; int neq = 0;
        for (uint32_t j = 0; j < engine.n_vocab(); ++j) {
          double d = std::fabs((double)l1[j] - (double)l2[j]);
          if (d > md) md = d;
          if (l1[j] != l2[j]) neq++;
        }
        std::fprintf(stderr, "VFYST p=%u maxdiff=%g neq=%d am1=%u am2=%u\n", p, md, neq,
                     top5_of(l1.data())[0], top5_of(l2.data())[0]);
        engine.restore_verify_state(st1);
      }
      // Verify: accept the longest prefix of drafts matching the trunk argmax.
      h_acc.clear();
      uint32_t accepted = 0;
      uint32_t bonus = ref;
      if (mtp_batch) {
        // Single batched verify over [next, d0..d(KD-1)]: one weight-shared
        // forward pass replaces decode(next) + drafts verification.
        const uint32_t nv = engine.n_vocab();
        const uint32_t nb = KD + 1u;
        std::vector<uint32_t> toks(nb);
        toks[0] = next;
        for (uint32_t i = 0; i < KD; ++i) toks[i + 1u] = draft[i];
        std::vector<float> lb(static_cast<size_t>(nb) * nv);
        std::vector<float> hb(static_cast<size_t>(nb) * hc_dim);
        t_ph = now_ms();
        engine.decode_batch(*be, toks.data(), nb, lb.data(), true, hb.data());
        if (mtiming) add_t(tm_verify, t_ph);
        uint32_t exp = top5_of(lb.data())[0];
        bonus = exp;
        for (uint32_t i = 0; i < KD; ++i) {
          if (draft[i] != exp) break;
          accepted++;
          exp = top5_of(lb.data() + static_cast<size_t>(i + 1u) * nv)[0];
          bonus = exp;
        }
        if (std::getenv("KLLM_MTP_BATCH_DBG")) {
          std::fprintf(stderr, "BDBG p=%u ref=%u dr=", p, top5_of(lb.data())[0]);
          for (uint32_t i = 0; i < KD; ++i) std::fprintf(stderr, "%u", draft[i]);
          std::fprintf(stderr, " lb=");
          for (uint32_t i = 0; i < nb; ++i) std::fprintf(stderr, "%u", top5_of(lb.data() + (size_t)i * nv)[0]);
          std::fprintf(stderr, " acc=%u\n", accepted);
        }
        // h_acc[0..accepted] = hidden after next / each accepted draft.
        for (uint32_t i = 0; i <= accepted; ++i)
          h_acc.emplace_back(hb.begin() + static_cast<size_t>(i) * hc_dim,
                             hb.begin() + static_cast<size_t>(i + 1) * hc_dim);
        // Zero-copy commit: pick the dn state slots / attn KV length / PLE state
        // at next+accepted and fix the engine position (no snapshot copies, no replay).
        t_ph = now_ms();
        engine.commit_batch_verify(accepted);
        if (mtiming) add_t(tm_restore, t_ph);
        for (uint32_t i = 0; i < accepted; ++i) {
          if (static_cast<int>(out_ids.size()) >= max_tokens) break;
          out_ids.push_back(draft[i]);
          history.push_back(draft[i]);
          if (!quiet) { std::vector<uint32_t> one{draft[i]}; std::fputs(tk.decode(one).c_str(), stdout); std::fflush(stdout); }
        }
      } else {
        h_acc.push_back(h_cur);  // H_p after decoding `next`
        const uint32_t ref0 = ref;
        std::vector<uint32_t> sqrefs;
        for (uint32_t i = 0; i < K; ++i) {
          if (draft[i] != ref) break;
          if (engine.pos() + 1 >= engine.n_ctx()) break;
          accepted++;
          out_ids.push_back(draft[i]);
          history.push_back(draft[i]);
          if (!quiet) { std::vector<uint32_t> one{draft[i]}; std::fputs(tk.decode(one).c_str(), stdout); std::fflush(stdout); }
          engine.decode(*be, draft[i], logits.data());
          ref = top5_of(logits.data())[0];
          sqrefs.push_back(ref);
          { const auto& r = engine.residual(); std::copy(r.begin(), r.end(), h_cur.begin()); }
          h_acc.push_back(h_cur);
          bonus = ref;
          if (static_cast<int>(out_ids.size()) >= max_tokens) break;
        }
        if (std::getenv("KLLM_MTP_BATCH_DBG")) {
          std::fprintf(stderr, "SDBG p=%u ref=%u dr=", p, ref0);
          for (uint32_t i = 0; i < K; ++i) std::fprintf(stderr, "%u", draft[i]);
          std::fprintf(stderr, " sq=");
          for (uint32_t i = 0; i < sqrefs.size(); ++i) std::fprintf(stderr, "%u", sqrefs[i]);
          std::fprintf(stderr, " acc=%u\n", accepted);
        }
      }
      n_accept += accepted;
      n_steps++;
      // Roll the MTP cache back to the real catch-up point, then re-catch-up over
      // the accepted tokens + bonus using the trunk hidden (not the draft hidden).
      t_ph = now_ms();
      mtp->truncate(base);
      for (uint32_t i = 0; i < accepted; ++i)
        mtp->step(*be, draft[i], h_acc[i].data(), p + 1 + i, h_next.data());
      if (mtiming) add_t(tm_catchup, t_ph);
      h_prev = h_acc[accepted];
      next = bonus;
      if (next >= engine.n_vocab()) { std::fprintf(stderr, "kllm: invalid spec token\n"); return 1; }
    }
    std::fprintf(stderr, "mtp spec: steps=%llu drafts=%llu accepted=%llu accept/draft=%.3f gained/step=%.3f\n",
                 (unsigned long long)n_steps, (unsigned long long)n_draft,
                 (unsigned long long)n_accept,
                 n_draft ? (double)n_accept / (double)n_draft : 0.0,
                 n_steps ? (double)(n_accept + n_steps) / (double)n_steps : 0.0);

    if (mtiming)
      std::fprintf(stderr, "MTIM dec_next=%.0f draft=%.0f save=%.0f verify=%.0f restore=%.0f replay=%.0f catchup=%.0f (ms total)\n",
                   tm_dec, tm_draft, tm_save, tm_verify, tm_restore, tm_replay, tm_catchup);  } else
  for (int step = 0; step < max_tokens; ++step) {
    if (!ignore_eos && is_stop(next, stops)) break;
    out_ids.push_back(next);
    history.push_back(next);
    if (!quiet) {
      std::vector<uint32_t> one;
      one.push_back(next);
      const std::string piece = tk.decode(one);
      std::fputs(piece.c_str(), stdout);
      std::fflush(stdout);
    }
    if (step + 1 >= max_tokens) break;
    if (engine.pos() + 1 >= engine.n_ctx()) break;
    const double t_step0 = now_ms();
    const uint32_t decoded = next;
    std::vector<uint32_t> t5;
    if (greedy) {
      if (mtp_k > 0) {
        engine.decode(*be, next, logits.data());
        t5 = top5_of(logits.data());
        next = t5[0];
      } else {
        next = engine.decode_argmax(*be, next);
      }
    } else {
      engine.decode(*be, next, logits.data());
      next = sampler.sample(logits.data(), engine.n_vocab(), history);
      t5 = top5_of(logits.data());
    }
    mtp_record(decoded, std::move(t5));
    if (tok_times) {
      const double tn = now_ms();
      tok_step_ms.push_back(tn - t_step0);
      tok_elapsed_ms.push_back(tn - t_dec0);
    }
    if (next >= engine.n_vocab()) {
      std::fprintf(stderr, "kllm: invalid token at step %d: %u\n", step, next);
      return 1;
    }

  }
  const double decode_ms = now_ms() - t_dec0;
  if (tok_times) {
    for (size_t i = 0; i < tok_step_ms.size(); ++i)
      std::fprintf(stderr, "KLLM_TOK %zu %.2f %.2f\n", i + 1,
                   tok_step_ms[i], tok_elapsed_ms[i]);
  }
  if (!quiet) std::printf("\n");
  if (quiet) {
    const std::string reply = tk.decode(out_ids);
    std::printf("%s\n", reply.c_str());
  }
  const double pre_tps = prefill_ms > 0.0
                             ? static_cast<double>(ids.size()) * 1000.0 / prefill_ms
                             : 0.0;
  const size_t dec_tokens = out_ids.empty() ? 0 : out_ids.size() - 1;
  const double dec_tps = decode_ms > 0.0
                             ? static_cast<double>(dec_tokens) * 1000.0 / decode_ms
                             : 0.0;
  std::printf("prefill: %zu tokens in %.1f ms (%.2f tok/s)\n", ids.size(), prefill_ms, pre_tps);
  std::printf("decode: %zu tokens in %.1f ms (%.2f tok/s, %.2f ms/token)\n", dec_tokens,
              decode_ms, dec_tps, dec_tokens == 0 ? 0.0 : decode_ms / dec_tokens);
  if (mtp_k > 0 && engine.mtp() && !mtp_spec) {
    std::vector<uint32_t> seq = mtp_seq;
    seq.push_back(next);
    const uint32_t hc_dim = engine.hc() * engine.n_embd();
    const auto res = mtp_measure(*be, *engine.mtp(), seq, mtp_hid, mtp_top5,
                                 static_cast<uint32_t>(ids.size()), static_cast<uint32_t>(mtp_k),
                                 hc_dim);
    for (const auto& a : res) {
      const uint64_t all_steps = a.draft_steps + a.positions;
      std::printf("mtp k=%u: pos=%llu accept=%.3f gained=%.3f top5=%.3f draft_ms=%.1f prefix=[", a.k,
                  (unsigned long long)a.positions, a.mean_accepted, a.mean_gained, a.top5_overlap,
                  all_steps ? a.draft_seconds * 1000.0 / static_cast<double>(all_steps) : 0.0);
      for (size_t j = 0; j < a.prefix_match.size(); ++j)
        std::printf("%s%llu", j ? "," : "", (unsigned long long)a.prefix_match[j]);
      std::printf("]\n");
    }
    if (std::getenv("KLLM_MTP_ISOLATE")) {
      const char* names[] = {"full", "no_attn", "no_moe", "identity"};
      for (uint32_t sm = 0; sm < 4; ++sm) {
        engine.mtp()->skip_mask = sm;
        const auto r1 = mtp_measure(*be, *engine.mtp(), seq, mtp_hid, mtp_top5,
                                    static_cast<uint32_t>(ids.size()), 1u, hc_dim);
        std::printf("mtp isolate %s: accept=%.3f top5=%.3f\n", names[sm], r1[0].mean_accepted,
                    r1[0].top5_overlap);
      }
      engine.mtp()->skip_mask = 0;
    }
  }
  const EngineStats st = engine.stats();
  const MemoryReport m = engine.memory();
  std::printf("mem: res %.3f pool %.3f/%.3f kv %.3f rec %.3f work %.3f uploaded %.3f GiB | "
              "expert hits %llu misses %llu evict %llu rej %llu\n",
              m.resident_bytes / 1073741824.0, m.pool_used_bytes / 1073741824.0,
              m.pool_capacity_bytes / 1073741824.0, m.kv_bytes / 1073741824.0,
              m.recurrent_bytes / 1073741824.0, m.work_bytes / 1073741824.0,
              (m.uploaded_bytes + m.expert_device_bytes) / 1073741824.0,
              static_cast<unsigned long long>(st.expert_hits),
              static_cast<unsigned long long>(st.expert_misses),
              static_cast<unsigned long long>(st.pool.evictions),
              static_cast<unsigned long long>(st.pool.rejected));
  if (st.kv_faults || st.kv_evictions) {
    std::printf("kv paging: %llu faults %llu evictions\n",
                static_cast<unsigned long long>(st.kv_faults),
                static_cast<unsigned long long>(st.kv_evictions));
  }
  if (lopt.profile) {
    std::printf("attn delta: proj %.3f wait %.3f idx %.3f gqa %.3f\n",
                st.attn_proj_seconds - st_pre.attn_proj_seconds,
                st.attn_wait_seconds - st_pre.attn_wait_seconds,
                st.attn_idx_seconds - st_pre.attn_idx_seconds,
                st.attn_gqa_seconds - st_pre.attn_gqa_seconds);
    std::printf("prof delta: mix %.3f dn %.3f attn %.3f router %.3f moe %.3f head %.3f\n",
                st.prof_mix_seconds - st_pre.prof_mix_seconds,
                st.prof_dn_seconds - st_pre.prof_dn_seconds,
                st.prof_attn_seconds - st_pre.prof_attn_seconds,
                st.prof_router_seconds - st_pre.prof_router_seconds,
                st.prof_moe_seconds - st_pre.prof_moe_seconds,
                st.prof_head_seconds - st_pre.prof_head_seconds);
    std::printf("prefetch delta: bytes %.3f GiB io %.3f busy %.3f\n",
                (st.prefetch.bytes - st_pre.prefetch.bytes) / 1073741824.0,
                st.prefetch.io_seconds - st_pre.prefetch.io_seconds,
                st.prefetch.busy_seconds - st_pre.prefetch.busy_seconds);
    std::printf("phase: ple %.3f mix %.3f dn %.3f attn %.3f route %.3f moe %.3f head %.3f gather %.3f\n",
                st.ple_seconds, st.mix_seconds, st.dn_seconds, st.attn_layer_seconds,
                st.route_seconds, st.moe_seconds, st.head_seconds, st.gather_seconds);
    std::printf("prof: mix %.3f dn %.3f attn %.3f router %.3f moe %.3f head %.3f\n",
                st.prof_mix_seconds, st.prof_dn_seconds, st.prof_attn_seconds,
                st.prof_router_seconds, st.prof_moe_seconds, st.prof_head_seconds);
    std::printf("prof v3: ple %.3f attn_mix %.3f attn_layer %.3f attn_moe %.3f dn_range %.3f\n",
                st.prof_v3_ple_seconds, st.prof_v3_attn_mix_seconds,
                st.prof_v3_attn_layer_seconds, st.prof_v3_attn_moe_seconds,
                st.prof_v3_dn_range_seconds);
    std::printf("prof attn: forward %.3f combine %.3f\n",
                st.prof_v3_attn_forward_seconds, st.prof_v3_attn_combine_seconds);
    std::printf("prefetch: jobs %llu bytes %.3f GiB io %.3f busy %.3f | tokens %llu decode_s %.3f\n",
                static_cast<unsigned long long>(st.prefetch.jobs),
                st.prefetch.bytes / 1073741824.0, st.prefetch.io_seconds,
                st.prefetch.busy_seconds, static_cast<unsigned long long>(st.tokens),
                st.decode_seconds);
    std::printf("decode delta: wall %.3f ple %.3f mix %.3f dn %.3f attn %.3f route %.3f moe %.3f head %.3f gather %.3f | pj %llu pbusy %.3f\n",
                decode_ms / 1000.0,
                st.ple_seconds - st_pre.ple_seconds,
                st.mix_seconds - st_pre.mix_seconds,
                st.dn_seconds - st_pre.dn_seconds,
                st.attn_layer_seconds - st_pre.attn_layer_seconds,
                st.route_seconds - st_pre.route_seconds,
                st.moe_seconds - st_pre.moe_seconds,
                st.head_seconds - st_pre.head_seconds,
                st.gather_seconds - st_pre.gather_seconds,
                static_cast<unsigned long long>(st.prefetch.jobs - st_pre.prefetch.jobs),
                st.prefetch.busy_seconds - st_pre.prefetch.busy_seconds);
  }
  engine.unpin_expert_storage(*be);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string model_path;
  std::string fetch_addr;
  std::string prompt;
  std::string cubin_path = "/models/kllm_ops.cubin";
#if defined(KLLM_DEFAULT_CPU) || defined(KLLM_RASPI5)
  std::string backend_name = "cpu";
#else
  std::string backend_name = "kuda";
#endif
  std::string system_prompt = "You are a helpful assistant.";
  int max_tokens = 64;
  uint32_t ctx = 2048;
  bool ctx_set = false;
  bool raw = false;
  bool ignore_eos = false;
  bool show_tokens = false;
  bool quiet = false;
  size_t stdin_bytes = 0;
  std::vector<std::string> extra_shards;
  int64_t cache_mb = -1;
  std::string pool_config;
  std::string pack_path;
  int64_t kv_pool_blocks = -1;
#if defined(__ewokos__)
  // EwokOS sdfsd serialises NVMe commands behind one BSP lock; a few workers
  // hide the VFS/ext3 round trip without piling up on that lock.
  int prefetch_depth = 4;
#else
  int prefetch_depth = 32;
#endif
  bool preload = false;
  bool profile = false;
  bool host_route = false;
  bool ple_cache_flag = true;
  bool pack_routed_flag = false;
  if (const char* e = std::getenv("KLLM_PLE_SHARD")) {
    if (*e) extra_shards.push_back(e);
  }
  if (const char* e = std::getenv("KLLM_SHARD")) {
    if (*e) extra_shards.push_back(e);
  }
  if (const char* e = std::getenv("KLLM_CACHE_MB")) {
    if (*e) cache_mb = std::strtoll(e, nullptr, 10);
  }
  if (const char* e = std::getenv("KLLM_KV_POOL_BLOCKS")) {
    if (*e) kv_pool_blocks = std::strtoll(e, nullptr, 10);
  }
  if (const char* e = std::getenv("KLLM_PACK")) {
    if (*e) pack_path = e;
  }
  if (const char* e = std::getenv("KLLM_CTX")) {
    if (*e) {
      ctx = static_cast<uint32_t>(std::strtoul(e, nullptr, 10));
      ctx_set = true;
    }
  }
  SamplerConfig scfg;
  scfg.temp = 0.0f;
  scfg.top_p = 0.9f;
  scfg.top_k = 0;
  scfg.seed = 0;

  if (argc >= 2 && std::string(argv[1]) == "matvec") {
    const std::string ty = argc > 2 ? argv[2] : "q4";
    const uint64_t rows = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 32768;
    const uint64_t cols = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 4096;
    const int reps = argc > 5 ? std::atoi(argv[5]) : 3;
    const int th = argc > 6 ? std::atoi(argv[6]) : 0;
    if (th > 0) set_cpu_matvec_threads(th);
    const GGMLType type = (ty == "q6") ? GGMLType::Q6_K : GGMLType::Q4_K;
    const uint64_t rbytes = (cols / 256) * (type == GGMLType::Q4_K ? 144 : 210);
    uint8_t* w = static_cast<uint8_t*>(std::malloc(rows * rbytes));
    float* x = static_cast<float*>(std::malloc(cols * sizeof(float)));
    float* y = static_cast<float*>(std::malloc(rows * sizeof(float)));
    if (!w || !x || !y) {
      std::fprintf(stderr, "matvec: alloc failed\n");
      return 1;
    }
    std::memset(w, 0x11, rows * rbytes);
    for (uint64_t i = 0; i < cols; ++i) x[i] = 0.01f * static_cast<float>((i % 13) - 6);
    matvec_quant(type, w, x, y, rows, cols);
    const double t0 = now_ms();
    for (int r = 0; r < reps; ++r)
      matvec_quant(type, w, x, y, rows, cols);
    const double dt = now_ms() - t0;
    const double bytes = static_cast<double>(rows) * rbytes * reps;
    std::fprintf(stderr, "matvec %s %llux%llu x%d in %.2f ms, %.1f GB/s\n",
                 ty.c_str(), (unsigned long long)rows,
                 (unsigned long long)cols, reps, dt, bytes / 1e6 / dt);
    std::free(w); std::free(x); std::free(y);
    return 0;
  }
  if (argc >= 2 && std::string(argv[1]) == "nvfp4bw") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("nvfp4bw: FAIL no kuda backend\n"); return 1; }
      uint64_t rows = 8192, cols = 2048;
      int reps = 20;
      if (argc > 3) rows = std::strtoull(argv[3], nullptr, 10);
      if (argc > 4) cols = std::strtoull(argv[4], nullptr, 10);
      if (argc > 5) reps = std::max(1, std::atoi(argv[5]));
      const size_t wb_bytes = (size_t)(rows * (cols / 64) * 36);
      std::vector<uint8_t> wb(wb_bytes);
      for (size_t i = 0; i < wb_bytes; i += 36) {
        wb[i] = 0x28; wb[i + 1] = 0x28; wb[i + 2] = 0x28; wb[i + 3] = 0x28;
        for (int j = 0; j < 32; ++j) wb[i + 4 + j] = 0x33;
      }
      std::vector<float> xv(cols, 0.125f);
      std::unique_ptr<Buffer> w = be->alloc(wb_bytes);
      std::unique_ptr<Buffer> x = be->alloc(cols * sizeof(float));
      std::unique_ptr<Buffer> y = be->alloc(rows * sizeof(float));
      be->copy_to_device(*w, wb.data(), wb_bytes);
      be->copy_to_device(*x, xv.data(), cols * sizeof(float));
      if (be->repacks_weights())
        be->prepare_weight(w->data(), GGMLType::NVFP4, rows, cols, wb_bytes);
      be->synchronize();
      if (std::getenv("KLLM_RP_DBG")) {
        std::vector<uint8_t> rb(64);
        be->copy_to_host(rb.data(), w->data(), rb.size());
        std::printf("nvfp4bw: rp bytes:");
        for (size_t i = 0; i < rb.size(); ++i) std::printf(" %02x", rb[i]);
        std::printf("\n");
      }
      double t0 = now_ms();
      for (int i = 0; i < reps; ++i)
        be->matvec_device(GGMLType::NVFP4, w->data(), x->data(), y->data(), rows, cols);
      be->synchronize();
      double ms = (now_ms() - t0) / reps;
      std::printf("nvfp4bw: nvfp4 %llux%llu %.3f ms  %.1f GB/s (%.1f us/launch)\n",
                  (unsigned long long)rows, (unsigned long long)cols, ms,
                  (double)wb_bytes / (ms * 1e6),
                  ms * 1000.0);
      {
        float yh[4] = {0, 0, 0, 0};
        const size_t ncopy = rows < 4 ? static_cast<size_t>(rows) : 4;
        be->copy_to_host(yh, y->data(), ncopy * sizeof(float));
        std::printf("nvfp4bw: y0=%.6f y1=%.6f y2=%.6f y3=%.6f\n",
                    yh[0], yh[1], yh[2], yh[3]);
      }
      {
        double tr0 = now_ms();
        bool bok = true;
        for (int i = 0; i < reps; ++i)
          if (!be->bw_probe(w->data(), wb_bytes, y->data())) { bok = false; break; }
        be->synchronize();
        double rms = (now_ms() - tr0) / reps;
        if (bok)
          std::printf("nvfp4bw: rawread %llu bytes %.3f ms  %.1f GB/s\n",
                      (unsigned long long)wb_bytes, rms,
                      (double)wb_bytes / (rms * 1e6));
        else
          std::printf("nvfp4bw: rawread unavailable\n");
      }
      /* same byte count in F32 for the f32 gemv kernel */
      uint64_t frows = (uint64_t)(wb_bytes / (cols * sizeof(float)));
      if (frows >= 8) {
        std::vector<float> fw(frows * cols, 0.1f);
        frows = (frows / 8) * 8;
        std::unique_ptr<Buffer> fbuf = be->alloc(frows * cols * sizeof(float));
        be->copy_to_device(*fbuf, fw.data(), frows * cols * sizeof(float));
        be->synchronize();
        t0 = now_ms();
        for (int i = 0; i < reps; ++i)
          be->matvec_device(GGMLType::F32, fbuf->data(), x->data(), y->data(), frows, cols);
        be->synchronize();
        ms = (now_ms() - t0) / reps;
        double fbytes = (double)frows * cols * sizeof(float);
        std::printf("nvfp4bw: f32 %llux%llu %.3f ms  %.1f GB/s (%.1f us/launch)\n",
                    (unsigned long long)frows, (unsigned long long)cols, ms,
                    fbytes / (ms * 1e6), ms * 1000.0);
      }
      {
        const uint64_t tr = 8, tc = 256;
        std::vector<uint8_t> tw((size_t)(tr * (tc / 64) * 36), 0x28);
        for (size_t i = 0; i < tw.size(); i += 36)
          for (int j = 0; j < 32; ++j) tw[i + 4 + j] = (j & 1) ? 0xcc : 0x44;
        std::vector<float> tx((size_t)tc, 0.1f), ty((size_t)tr, 0.f);
        std::unique_ptr<Buffer> tb = be->alloc(tr * (tc / 64) * 36);
        std::unique_ptr<Buffer> txb = be->alloc(tc * 4);
        std::unique_ptr<Buffer> tyb = be->alloc(tr * 4);
        be->copy_to_device(*tb, tw.data(), tw.size());
        be->copy_to_device(*txb, tx.data(), tc * 4);
        be->synchronize();
        t0 = now_ms();
        for (int i = 0; i < 200; ++i)
          be->matvec_device(GGMLType::NVFP4, tb->data(), txb->data(), tyb->data(), tr, tc);
        double tenq = now_ms() - t0;
        be->synchronize();
        double ttot = now_ms() - t0;
        std::printf("nvfp4bw: tiny nvfp4 enqueue %.1f us total %.1f us\n",
                    tenq * 1000.0 / 200.0, ttot * 1000.0 / 200.0);
        std::unique_ptr<Buffer> tfw = be->alloc(tr * tc * 4);
        std::unique_ptr<Buffer> tfy = be->alloc(tr * 4);
        std::vector<float> tfv((size_t)(tr * tc), 0.1f);
        be->copy_to_device(*tfw, tfv.data(), tfv.size() * 4);
        be->synchronize();
        t0 = now_ms();
        for (int i = 0; i < 200; ++i)
          be->matvec_device(GGMLType::F32, tfw->data(), txb->data(), tfy->data(), tr, tc);
        be->synchronize();
        double tms = (now_ms() - t0) / 200.0;
        std::printf("nvfp4bw: tiny f32 launch %.1f us\n", tms * 1000.0);
      }
      return 0;
    } catch (const std::exception& e) {
      std::printf("nvfp4bw: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "pfbw") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    uint64_t rows = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 8192;
    uint64_t cols = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 2048;
    uint32_t T = argc > 5 ? static_cast<uint32_t>(std::atoi(argv[5])) : 5;
    int reps = argc > 6 ? std::max(1, std::atoi(argv[6])) : 10;
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("pfbw: FAIL no kuda backend\n"); return 1; }
      const size_t wb_bytes = (size_t)(rows * (cols / 64) * 36);
      const bool pw_rand = std::getenv("PFW_RAND") != nullptr;
      const uint8_t pw_sc = std::getenv("PFW_SCALE") ? (uint8_t)std::strtoul(std::getenv("PFW_SCALE"), nullptr, 0) : (uint8_t)0x28;
      const uint8_t pw_data = std::getenv("PFW_DATA") ? (uint8_t)std::strtoul(std::getenv("PFW_DATA"), nullptr, 0) : (uint8_t)0x33;
      const float pw_x = std::getenv("PFW_X") ? (float)std::atof(std::getenv("PFW_X")) : 0.125f;
      std::vector<uint8_t> wb(wb_bytes);
      uint64_t pw_seed = 0x123456789abcdefULL;
      auto pw_rnd = [&]() -> uint32_t {
        pw_seed = pw_seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return (uint32_t)(pw_seed >> 32);
      };
      for (size_t i = 0; i < wb_bytes; i += 36) {
        if (pw_rand) {
          for (int j = 0; j < 4; ++j) wb[i + j] = (uint8_t)(0x30u + (pw_rnd() % 8u));
          for (int j = 0; j < 32; ++j) wb[i + 4 + j] = (uint8_t)(pw_rnd() & 0xffu);
        } else {
          wb[i] = pw_sc; wb[i + 1] = pw_sc; wb[i + 2] = pw_sc; wb[i + 3] = pw_sc;
          for (int j = 0; j < 32; ++j) wb[i + 4 + j] = pw_data;
        }
      }
      std::vector<float> xv((size_t)T * cols, pw_x);
      if (pw_rand) {
        for (size_t i = 0; i < xv.size(); ++i)
          xv[i] = ((int)(pw_rnd() % 4001u) - 2000) * 0.001f;
      }
      std::unique_ptr<Buffer> w = be->alloc(wb_bytes);
      std::unique_ptr<Buffer> x = be->alloc((size_t)T * cols * sizeof(float));
      std::unique_ptr<Buffer> y = be->alloc((size_t)T * rows * sizeof(float));
      be->copy_to_device(*w, wb.data(), wb_bytes);
      be->copy_to_device(*x, xv.data(), xv.size() * sizeof(float));
      be->synchronize();
      double t0 = now_ms();
      for (int r = 0; r < reps; ++r) {
        if (!be->prefill_gemm(GGMLType::NVFP4, w->data(), x->data(), y->data(),
                              rows, cols, T)) {
          std::printf("pfbw: prefill_gemm unsupported\n");
          return 1;
        }
      }
      double tenq = (now_ms() - t0) / reps;
      be->synchronize();
      double ms = (now_ms() - t0) / reps;
      std::printf("pfbw: %llux%llu T=%u %.3f ms  %.1f GB/s weight, %.3f ms/token enq=%.3f\n",
                  (unsigned long long)rows, (unsigned long long)cols, T, ms,
                  (double)wb_bytes * reps / (ms * 1e6 * reps), ms / T, tenq);
      std::vector<float> yh((size_t)T * rows);
      be->copy_to_host(yh.data(), y->data(), yh.size() * sizeof(float));
      std::printf("pfbw: y[0]=%.3f y[last]=%.3f (expect %.3f)\n",
                  yh[0], yh[(size_t)(T - 1) * rows], 96.0);
      if (pw_rand) {
        const size_t nb = (size_t)(cols / 64u);
        const size_t rb = nb * 36u;
        std::vector<float> xdq((size_t)T * cols);
        for (uint32_t tok = 0; tok < T; ++tok) {
          for (size_t eb = 0; eb < nb * 4u; ++eb) {
            const float *xs = &xv[(size_t)tok * cols + eb * 16u];
            float amax = 0.0f;
            for (int i = 0; i < 16; ++i) amax = std::max(amax, std::fabs(xs[i]));
            uint32_t sb = h_ue4m3_enc(amax / 6.0f);
            float sv = h_ue4m3_val(sb);
            float qinv = (sv > 0.0f) ? (1.0f / sv) : 0.0f;
            for (int i = 0; i < 16; ++i)
              xdq[(size_t)tok * cols + eb * 16u + i] =
                  h_e2m1_val((int)h_e2m1_enc(xs[i] * qinv)) * sv;
          }
        }
        double max_abs = 0.0, max_ref = 0.0, sumsq = 0.0;
        for (uint32_t tok = 0; tok < T; ++tok) {
          for (uint64_t r = 0; r < rows; ++r) {
            double acc = 0.0;
            for (size_t b = 0; b < nb; ++b) {
              const uint8_t *blk = &wb[(size_t)r * rb + b * 36u];
              for (int kb = 0; kb < 4; ++kb) {
                float ws = h_ue4m3_val(blk[kb]);
                for (int i = 0; i < 16; ++i) {
                  uint8_t byte = blk[4 + kb * 8 + (i & 7)];
                  int nib = (i < 8) ? (byte & 15) : (byte >> 4);
                  double w = (double)(h_e2m1_val(nib) * ws);
                  double xq = (double)xdq[(size_t)tok * cols + b * 64u + kb * 16 + i];
                  acc += w * xq;
                }
              }
            }
            double got = yh[(size_t)tok * rows + r];
            double e = std::fabs(got - acc);
            if (e > max_abs) max_abs = e;
            if (std::fabs(acc) > max_ref) max_ref = std::fabs(acc);
            sumsq += e * e;
          }
        }
        std::printf("pfbw: RAND max_abs=%.6g rel=%.6g\n", max_abs,
                    max_ref > 0 ? max_abs / max_ref : max_abs);
      }
      return 0;
    } catch (const std::exception& e) {
      std::printf("pfbw: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "qkvtest") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    const uint64_t nq = 2048, nk = 512, nv = 512, cols = 2048, hd = 64;
    const int pos = 7;
    const float base = 500000.0f;
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("qkvtest: FAIL no kuda backend\n"); return 1; }
      uint64_t seed = 12345;
      auto rnd = [&]() -> uint32_t {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return (uint32_t)(seed >> 32);
      };
      auto mk = [&](uint64_t rows) {
        size_t nb = (size_t)rows * (cols / 64) * 36;
        std::vector<uint8_t> wb(nb);
        for (size_t i = 0; i < nb; i += 36) {
          for (int j = 0; j < 4; ++j) wb[i + j] = (uint8_t)((rnd() % 0x60) + 1);
          for (int j = 0; j < 32; ++j) wb[i + 4 + j] = (uint8_t)rnd();
        }
        std::unique_ptr<Buffer> w = be->alloc(nb);
        be->copy_to_device(*w, wb.data(), nb);
        if (be->repacks_weights())
          be->prepare_weight(w->data(), GGMLType::NVFP4, rows, cols, nb);
        return w;
      };
      std::unique_ptr<Buffer> wq = mk(nq);
      std::unique_ptr<Buffer> wk = mk(nk);
      std::unique_ptr<Buffer> wv = mk(nv);
      std::vector<float> xv(cols);
      for (uint64_t i = 0; i < cols; ++i) xv[i] = ((float)(int)(rnd() % 2001) - 1000.0f) * 0.001f;
      std::unique_ptr<Buffer> x = be->alloc(cols * sizeof(float));
      be->copy_to_device(*x, xv.data(), cols * sizeof(float));
      std::vector<float> tab(512 * hd, 0.0f);
      for (int p = 0; p < 512; ++p)
        for (int j = 0; j < (int)(hd / 2); ++j) {
          float freq = std::pow(base, -(float)(2 * j) / (float)hd);
          float ang = (float)p * freq;
          tab[(size_t)p * hd + j] = std::cos(ang);
          tab[(size_t)p * hd + (hd / 2) + j] = std::sin(ang);
        }
      std::unique_ptr<Buffer> tabd = be->alloc(tab.size() * sizeof(float));
      be->copy_to_device(*tabd, tab.data(), tab.size() * sizeof(float));
      be->set_rope_lut(tabd->data(), 512, hd);
      std::unique_ptr<Buffer> qf = be->alloc(nq * 4), kf = be->alloc(nk * 4), vf = be->alloc(nv * 4);
      std::unique_ptr<Buffer> qr = be->alloc(nq * 4), kr = be->alloc(nk * 4), vr = be->alloc(nv * 4);
      bool okf = be->matvec_qkv_norm_rope(GGMLType::NVFP4, wq->data(), qf->data(), nq,
                                          wk->data(), kf->data(), nk,
                                          wv->data(), vf->data(), nv,
                                          x->data(), nullptr, x->data(), cols, 0.0f,
                                          (uint32_t)pos, base, nullptr, (uint32_t)hd);
      bool okr = be->matvec_fused3(GGMLType::NVFP4, wq->data(), qr->data(), nq,
                                   wk->data(), kr->data(), nk,
                                   wv->data(), vr->data(), nv, x->data(), cols);
      if (okr) okr = be->rope_qk_fused(static_cast<float*>(qr->data()), (uint32_t)(nq / hd),
                                       static_cast<float*>(kr->data()), (uint32_t)(nk / hd),
                                       (uint32_t)hd, (uint32_t)pos, base, nullptr, false);
      be->synchronize();
      std::printf("qkvtest: fused=%d ref=%d\n", (int)okf, (int)okr);
      if (!okf || !okr) return 1;
      std::vector<float> a(nq), b(nq), akv(nk), bkv(nk), av(nv), bv(nv);
      be->copy_to_host(a.data(), qf->data(), nq * 4);
      be->copy_to_host(b.data(), qr->data(), nq * 4);
      be->copy_to_host(akv.data(), kf->data(), nk * 4);
      be->copy_to_host(bkv.data(), kr->data(), nk * 4);
      be->copy_to_host(av.data(), vf->data(), nv * 4);
      be->copy_to_host(bv.data(), vr->data(), nv * 4);
      auto md = [](const std::vector<float>& u, const std::vector<float>& v) {
        double m = 0.0, mx = 0.0;
        for (size_t i = 0; i < u.size(); ++i) {
          double d = std::fabs((double)u[i] - (double)v[i]);
          if (d > m) m = d;
          double a2 = std::fabs((double)u[i]);
          if (a2 > mx) mx = a2;
        }
        return std::make_pair(m, mx);
      };
      auto dq = md(a, b); auto dk = md(akv, bkv); auto dv = md(av, bv);
      std::printf("qkvtest: q maxdiff=%.3e (max=%.3e) k maxdiff=%.3e (max=%.3e) "
                  "v maxdiff=%.3e (max=%.3e) %s\n",
                  dq.first, dq.second, dk.first, dk.second, dv.first, dv.second,
                  (dq.first < 1e-2 && dk.first < 1e-2 && dv.first < 1e-2) ? "PASS" : "FAIL");
      return 0;
    } catch (const std::exception& e) {
      std::printf("qkvtest: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "fusedbw") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    int nm = argc > 3 ? std::atoi(argv[3]) : 2;
    uint64_t n0 = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 8192;
    uint64_t n1 = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 8192;
    uint64_t n2 = argc > 6 ? std::strtoull(argv[6], nullptr, 10) : 0;
    uint64_t cols = argc > 7 ? std::strtoull(argv[7], nullptr, 10) : 2048;
    int reps = argc > 8 ? std::max(1, std::atoi(argv[8])) : 20;
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("fusedbw: FAIL no kuda backend\n"); return 1; }
      auto mk = [&](uint64_t rows) {
        size_t nb = (size_t)rows * (cols / 64) * 36;
        std::vector<uint8_t> wb(nb);
        for (size_t i = 0; i < nb; i += 36) {
          wb[i] = 0x28; wb[i + 1] = 0x28; wb[i + 2] = 0x28; wb[i + 3] = 0x28;
          for (int j = 0; j < 32; ++j) wb[i + 4 + j] = 0x33;
        }
        std::unique_ptr<Buffer> w = be->alloc(nb);
        be->copy_to_device(*w, wb.data(), nb);
        if (be->repacks_weights())
          be->prepare_weight(w->data(), GGMLType::NVFP4, rows, cols, nb);
        return w;
      };
      std::unique_ptr<Buffer> w0 = mk(n0);
      std::unique_ptr<Buffer> w1 = mk(n1);
      std::unique_ptr<Buffer> w2 = (nm >= 3 && n2 > 0) ? mk(n2) : nullptr;
      std::vector<float> xv(cols, 0.125f);
      std::unique_ptr<Buffer> x = be->alloc(cols * sizeof(float));
      std::unique_ptr<Buffer> y0 = be->alloc(n0 * sizeof(float));
      std::unique_ptr<Buffer> y1 = be->alloc(n1 * sizeof(float));
      std::unique_ptr<Buffer> y2 = (nm >= 3 && n2 > 0) ? be->alloc(n2 * sizeof(float)) : nullptr;
      be->copy_to_device(*x, xv.data(), cols * sizeof(float));
      be->synchronize();
      double t0 = now_ms();
      for (int r = 0; r < reps; ++r) {
        bool ok = be->matvec_fused3(GGMLType::NVFP4, w0->data(), y0->data(), n0,
                                    w1->data(), y1->data(), n1,
                                    w2 ? w2->data() : nullptr,
                                    y2 ? y2->data() : nullptr,
                                    w2 ? n2 : 0, x->data(), cols);
        if (!ok) { std::printf("fusedbw: FAIL matvec_fused3 returned false\n"); return 1; }
      }
      be->synchronize();
      double ms = (now_ms() - t0) / reps;
      double bytes = 0;
      bytes += (double)n0 * (cols / 64) * 36;
      bytes += (double)n1 * (cols / 64) * 36;
      if (w2) bytes += (double)n2 * (cols / 64) * 36;
      float yh = 0; be->copy_to_host(&yh, y0->data(), sizeof(float));
      std::printf("fusedbw: nm=%d rows=%llu+%llu+%llu cols=%llu %.3f ms %.1f GB/s y0=%.3f\n",
                  nm, (unsigned long long)n0, (unsigned long long)n1,
                  (unsigned long long)n2, (unsigned long long)cols, ms,
                  bytes / (ms * 1e6), yh);
      return 0;
    } catch (const std::exception& e) {
      std::printf("fusedbw: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "gatebw") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("gatebw: FAIL no kuda backend\n"); return 1; }
      uint64_t rows = 8192, cols = 2048;
      int reps = 20;
      if (argc > 3) rows = std::strtoull(argv[3], nullptr, 10);
      if (argc > 4) cols = std::strtoull(argv[4], nullptr, 10);
      if (argc > 5) reps = std::max(1, std::atoi(argv[5]));
      const size_t nb = (size_t)rows * (cols / 64) * 36;
      std::vector<uint8_t> wb(nb);
      for (size_t i = 0; i < nb; i += 36) {
        wb[i] = 0x08; wb[i + 1] = 0x08; wb[i + 2] = 0x08; wb[i + 3] = 0x08;
        for (int j = 0; j < 32; ++j) wb[i + 4 + j] = 0x11;
      }
      std::vector<float> xv(cols, 0.125f);
      std::unique_ptr<Buffer> wg = be->alloc(nb);
      std::unique_ptr<Buffer> wu = be->alloc(nb);
      std::unique_ptr<Buffer> x = be->alloc(cols * sizeof(float));
      std::unique_ptr<Buffer> h = be->alloc(rows * sizeof(float));
      std::unique_ptr<Buffer> g = be->alloc(rows * sizeof(float));
      std::unique_ptr<Buffer> u = be->alloc(rows * sizeof(float));
      be->copy_to_device(*wg, wb.data(), nb);
      be->copy_to_device(*wu, wb.data(), nb);
      be->copy_to_device(*x, xv.data(), cols * sizeof(float));
      if (be->repacks_weights()) {
        be->prepare_weight(wg->data(), GGMLType::NVFP4, rows, cols, nb);
        be->prepare_weight(wu->data(), GGMLType::NVFP4, rows, cols, nb);
      }
      be->synchronize();
      double t0 = now_ms();
      for (int i = 0; i < reps; ++i)
        be->matvec_gate_silu(GGMLType::NVFP4, wg->data(), wu->data(), h->data(),
                             rows, x->data(), cols);
      be->synchronize();
      double ms = (now_ms() - t0) / reps;
      std::printf("gatebw: gate_silu %llux%llu %.3f ms  %.1f GB/s (%.1f us/launch)\n",
                  (unsigned long long)rows, (unsigned long long)cols, ms,
                  (double)(2 * nb) / (ms * 1e6), ms * 1000.0);
      be->matvec_device(GGMLType::NVFP4, wg->data(), x->data(), g->data(), rows, cols);
      be->matvec_device(GGMLType::NVFP4, wu->data(), x->data(), u->data(), rows, cols);
      be->synchronize();
      std::vector<float> hv(16), gv(16), uv(16);
      be->copy_to_host(hv.data(), h->data(), hv.size() * sizeof(float));
      be->copy_to_host(gv.data(), g->data(), gv.size() * sizeof(float));
      be->copy_to_host(uv.data(), u->data(), uv.size() * sizeof(float));
      double maxd = 0.0;
      for (int i = 0; i < 16; ++i) {
        const double gd = gv[i];
        const double exp_ref = gd / (1.0 + std::exp(-gd)) * uv[i];
        const double d = std::fabs(hv[i] - exp_ref);
        if (d > maxd) maxd = d;
      }
      std::printf("gatebw: check h0=%.5f ref0=%.5f max_diff=%.3e %s\n",
                  hv[0], gv[0] / (1.0 + std::exp(-gv[0])) * uv[0], maxd,
                  maxd < 1e-2 ? "PASS" : "FAIL");
      return 0;
    } catch (const std::exception& e) {
      std::printf("gatebw: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "devbench") {
    bool devbench_sync = false;
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    const std::string ty = argc > 3 ? argv[3] : "q4";
    const uint64_t rows = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 8192;
    const uint64_t cols = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 2048;
    const int reps = argc > 6 ? std::max(1, std::atoi(argv[6])) : 5;
    for (int i = 2; i < argc; ++i) {
      const std::string a = argv[i];
      if (a == "--q8-1") setenv("KLLM_Q8_1", "1", 1);
      else if (a == "--q4k-r8s1") setenv("KLLM_Q4K_R8S1", "1", 1);
      else if (a == "--fused3") setenv("KLLM_FUSED3", "1", 1);
      else if (a == "--no-fused3") setenv("KLLM_NO_FUSED3", "1", 1);
      else if (a == "--sync") devbench_sync = true;
    }
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("devbench: FAIL no kuda backend\n"); return 1; }
      if (ty == "q4f3" || ty == "q6f3") {
        const GGMLType ft = ty == "q4f3" ? GGMLType::Q4_K : GGMLType::Q6_K;
        const uint64_t fbpe = ft == GGMLType::Q4_K ? 144 : 210;
        const uint64_t frb = (cols / 256) * fbpe;
        std::vector<uint8_t> fw(rows * frb, 0x11);
        std::vector<float> fx(cols, 0.01f);
        std::unique_ptr<Buffer> w0 = be->alloc(fw.size()), w1 = be->alloc(fw.size());
        std::unique_ptr<Buffer> y0 = be->alloc(rows * sizeof(float));
        std::unique_ptr<Buffer> y1 = be->alloc(rows * sizeof(float));
        std::unique_ptr<Buffer> xd = be->alloc(cols * sizeof(float));
        be->copy_to_device(*w0, fw.data(), fw.size());
        be->copy_to_device(*w1, fw.data(), fw.size());
        be->copy_to_device(*xd, fx.data(), fx.size());
        const bool ok = be->matvec_fused3(ft, w0->data(), y0->data(), rows,
                                          w1->data(), y1->data(), rows,
                                          nullptr, nullptr, 0, xd->data(), cols);
        if (!ok) { std::printf("devbench: FAIL fused3 declined\n"); return 1; }
        be->synchronize();
        const double t0 = now_ms();
        for (int r = 0; r < reps; ++r) {
          be->matvec_fused3(ft, w0->data(), y0->data(), rows,
                            w1->data(), y1->data(), rows,
                            nullptr, nullptr, 0, xd->data(), cols);
          if (devbench_sync) be->synchronize();
        }
        const double dt = now_ms() - t0;
        const double gb = 2.0 * static_cast<double>(fw.size()) * reps / 1e9;
        std::printf("devbench %s 2x%llux%llu x%d: %.2f ms, %.2f GB/s\n",
                    ty.c_str(), (unsigned long long)rows, (unsigned long long)cols,
                    reps, dt, gb * 1000.0 / dt);
        return 0;
      }
      GGMLType qt = GGMLType::Q4_K;
      uint64_t bpe = 144;
      if (ty == "q6") { qt = GGMLType::Q6_K; bpe = 210; }
      else if (ty == "f32") { qt = GGMLType::F32; bpe = 4; }
      uint64_t nbk = qt == GGMLType::F32 ? cols : cols / 256;
      uint64_t row_bytes = bpe == 4 ? cols * 4 : nbk * bpe;
      std::vector<uint8_t> wb(rows * row_bytes, 0x11);
      std::vector<float> xv(cols, 0.01f);
      std::unique_ptr<Buffer> wdp = be->alloc(wb.size());
      std::unique_ptr<Buffer> ydp = be->alloc(rows * sizeof(float));
      be->copy_to_device(*wdp, wb.data(), wb.size());
      be->matvec(qt, *wdp, xv.data(), *ydp, rows, cols);
      be->synchronize();
      const double t0 = now_ms();
      for (int r = 0; r < reps; ++r) {
        be->matvec(qt, *wdp, xv.data(), *ydp, rows, cols);
        if (devbench_sync) be->synchronize();
      }
      const double dt = now_ms() - t0;
      const double gb = static_cast<double>(wb.size()) * reps / 1e9;
      std::printf("devbench %s %llux%llu x%d: %.2f ms, %.2f GB/s\n",
                  ty.c_str(), (unsigned long long)rows, (unsigned long long)cols,
                  reps, dt, gb * 1000.0 / dt);
      return 0;
    } catch (const std::exception& e) {
      std::printf("devbench: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "gatesilutest") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) { std::printf("kllm gatesilutest: FAIL no kuda backend\n"); return 1; }
      const uint64_t nr = 48, nc = 512, nb = nr * (nc / 256);
      auto make_q4 = [&](uint64_t seed) {
        std::vector<uint8_t> wb(nb * 144, 0);
        for (uint64_t b = 0; b < nb; ++b) {
          uint8_t* blk = &wb[b * 144];
          const uint16_t d = fp32_to_fp16(0.01f + 0.003f * (float)((b + seed) % 5));
          const uint16_t mn = fp32_to_fp16(0.02f + 0.002f * (float)((b + seed) % 3));
          blk[0] = (uint8_t)(d & 0xff); blk[1] = (uint8_t)(d >> 8);
          blk[2] = (uint8_t)(mn & 0xff); blk[3] = (uint8_t)(mn >> 8);
          for (int i = 0; i < 12; ++i)
            blk[4 + i] = (uint8_t)(((b + seed) * 37 + i * 29 + 7) & 0x3f);
          for (int i = 0; i < 128; ++i)
            blk[16 + i] = (uint8_t)((((b + seed) * 7 + i * 5) & 0x0f) |
                                    ((((b + seed) * 3 + i * 11 + 2) & 0x0f) << 4));
        }
        return wb;
      };
      const std::vector<uint8_t> wgb = make_q4(0), wub = make_q4(3);
      std::vector<float> wgf(nr * nc), wuf(nr * nc);
      dequantize(GGMLType::Q4_K, wgb.data(), wgf.data(), nr * nc);
      dequantize(GGMLType::Q4_K, wub.data(), wuf.data(), nr * nc);
      std::vector<float> xv(nc);
      for (uint64_t k = 0; k < nc; ++k) xv[k] = (float)((int)(k % 13) - 6) * 0.125f;
      std::unique_ptr<Buffer> wg = be->alloc(wgb.size()), wu = be->alloc(wub.size());
      std::unique_ptr<Buffer> xb = be->alloc(nc * sizeof(float));
      std::unique_ptr<Buffer> hb = be->alloc(nr * sizeof(float));
      be->copy_to_device(*wg, wgb.data(), wgb.size());
      be->copy_to_device(*wu, wub.data(), wub.size());
      be->copy_to_device(*xb, xv.data(), xv.size() * sizeof(float));
      std::vector<float> ref(nr), got(nr);
      for (uint64_t r = 0; r < nr; ++r) {
        float g = 0.0f, u = 0.0f;
        for (uint64_t k = 0; k < nc; ++k) {
          g += wgf[r * nc + k] * xv[k];
          u += wuf[r * nc + k] * xv[k];
        }
        ref[r] = (g / (1.0f + std::exp(-g))) * u;
      }
      if (!be->matvec_gate_silu(GGMLType::Q4_K, wg->data(), wu->data(), hb->data(),
                                nr, xb->data(), nc)) {
        std::printf("kllm gatesilutest: FAIL kernel declined\n");
        return 1;
      }
      be->copy_to_host(got.data(), *hb, nr * sizeof(float));
      float md = 0.0f, mx = 1e-9f;
      for (uint64_t r = 0; r < nr; ++r) {
        const float d = std::fabs(got[r] - ref[r]);
        if (d > md) md = d;
        if (std::fabs(ref[r]) > mx) mx = std::fabs(ref[r]);
      }
      const bool ok = md <= 2e-3f * mx + 1e-4f;
      std::printf("kllm gatesilutest: gate_silu max_diff=%.3e rel=%.3e %s\n", md,
                  md / mx, ok ? "PASS" : "FAIL");
      return ok ? 0 : 1;
    } catch (const std::exception& e) {
      std::printf("kllm gatesilutest: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "backendtest") {
    const char* cubin = argc > 2 ? argv[2] : "/models/kllm_ops.cubin";
    for (int i = 3; i < argc; ++i) {
      const std::string a = argv[i];
      if (a == "q8" || a == "--q8-1") setenv("KLLM_Q8_1", "1", 1);
      else if (a == "--q4k-r8s1") setenv("KLLM_Q4K_R8S1", "1", 1);
      else if (a == "--fused3") setenv("KLLM_FUSED3", "1", 1);
      else if (a == "--no-fused3") setenv("KLLM_NO_FUSED3", "1", 1);
    }
    try {
      std::unique_ptr<Backend> be = make_kuda_backend(cubin);
      if (!be) {
        std::printf("kllm backendtest: FAIL no kuda backend (%s)\n", cubin);
        return 1;
      }
      std::printf("kllm backendtest: device=%s\n", be->describe().c_str());
      const uint64_t rows = 4, cols = 16;
      std::vector<float> w(rows * cols), x(cols), y(rows, 0.0f), ref(rows, 0.0f);
      for (uint64_t i = 0; i < rows * cols; ++i)
        w[i] = static_cast<float>((int)(i % 7) - 3) * 0.25f;
      for (uint64_t k = 0; k < cols; ++k)
        x[k] = static_cast<float>((int)(k % 5) - 2) * 0.5f;
      for (uint64_t r = 0; r < rows; ++r)
        for (uint64_t k = 0; k < cols; ++k)
          ref[r] += w[r * cols + k] * x[k];
      std::unique_ptr<Buffer> dw = be->alloc(w.size() * sizeof(float));
      std::unique_ptr<Buffer> dy = be->alloc(y.size() * sizeof(float));
      be->copy_to_device(*dw, w.data(), w.size() * sizeof(float));
      be->matvec(GGMLType::F32, *dw, x.data(), *dy, rows, cols);
      be->copy_to_host(y.data(), *dy, y.size() * sizeof(float));
      float maxdiff = 0.0f;
      for (uint64_t r = 0; r < rows; ++r) {
        const float d = std::fabs(y[r] - ref[r]);
        if (d > maxdiff) maxdiff = d;
      }
      std::printf("kllm backendtest: f32 gemv max_diff=%.3e %s\n", maxdiff,
                  maxdiff <= 1e-4f ? "PASS" : "FAIL");
      if (maxdiff > 1e-4f) return 1;
      for (int qi = 0; qi < 2; ++qi) {
        const GGMLType qt = qi == 0 ? GGMLType::Q4_K : GGMLType::Q6_K;
        const uint64_t nr = 12, nc = 512;
        const uint64_t blk_bytes = qt == GGMLType::Q4_K ? 144 : 210;
        const uint64_t nb = nr * (nc / 256);
        std::vector<uint8_t> wb(nb * blk_bytes, 0);
        for (uint64_t b = 0; b < nb; ++b) {
          uint8_t* blk = &wb[b * blk_bytes];
          if (qt == GGMLType::Q4_K) {
            const uint16_t d = fp32_to_fp16(0.01f + 0.003f * (float)(b % 5));
            const uint16_t mn = fp32_to_fp16(0.02f + 0.002f * (float)(b % 3));
            blk[0] = (uint8_t)(d & 0xff); blk[1] = (uint8_t)(d >> 8);
            blk[2] = (uint8_t)(mn & 0xff); blk[3] = (uint8_t)(mn >> 8);
            for (int i = 0; i < 12; ++i)
              blk[4 + i] = (uint8_t)((b * 37 + i * 29 + 7) & 0x3f);
            for (int i = 0; i < 128; ++i)
              blk[16 + i] = (uint8_t)(((b * 7 + i * 5) & 0x0f) |
                  ((((b * 3 + i * 11 + 2) & 0x0f)) << 4));
          } else {
            const uint16_t d = fp32_to_fp16(0.01f + 0.002f * (float)(b % 7));
            for (int i = 0; i < 192; ++i)
              blk[i] = (uint8_t)((b * 13 + i * 17 + 3) & 0xff);
            for (int i = 0; i < 16; ++i)
              blk[192 + i] = (uint8_t)((int)((b + i) % 9) - 4);
            blk[208] = (uint8_t)(d & 0xff); blk[209] = (uint8_t)(d >> 8);
          }
        }
        std::vector<float> xv(nc), yv(nr, 0.0f), yref(nr, 0.0f), wf(nr * nc);
        std::vector<float> xq(nc);
        for (uint64_t k = 0; k < nc; ++k)
          xv[k] = (float)((int)(k % 13) - 6) * 0.125f;
        for (uint64_t b = 0; b < nc / 32; ++b) {
          float amax = 0.0f;
          for (int i = 0; i < 32; ++i) {
            float a = std::fabs(xv[b * 32 + i]);
            if (a > amax) amax = a;
          }
          const float d = amax / 127.0f;
          const float inv = amax > 0.0f ? 127.0f / amax : 0.0f;
          for (int i = 0; i < 32; ++i) {
            float sx = xv[b * 32 + i] * inv;
            int q = sx >= 0.0f ? (int)(sx + 0.5f) : (int)(sx - 0.5f);
            if (q > 127) q = 127;
            if (q < -127) q = -127;
            xq[b * 32 + i] = d * (float)q;
          }
        }
        const bool use_q8 = std::getenv("KLLM_Q8_1") != nullptr;
        const std::vector<float>& xr = use_q8 ? xq : xv;
        dequantize(qt, wb.data(), wf.data(), nr * nc);
        for (uint64_t r = 0; r < nr; ++r)
          for (uint64_t k = 0; k < nc; ++k)
            yref[r] += wf[r * nc + k] * xr[k];
        std::unique_ptr<Buffer> wqb = be->alloc(wb.size());
        std::unique_ptr<Buffer> yqb = be->alloc(yv.size() * sizeof(float));
        be->copy_to_device(*wqb, wb.data(), wb.size());
        be->matvec(qt, *wqb, xv.data(), *yqb, nr, nc);
        be->copy_to_host(yv.data(), *yqb, yv.size() * sizeof(float));
        float qdiff = 0.0f, qmax = 1e-9f;
        for (uint64_t r = 0; r < nr; ++r) {
          const float d = std::fabs(yv[r] - yref[r]);
          if (d > qdiff) qdiff = d;
          if (std::fabs(yref[r]) > qmax) qmax = std::fabs(yref[r]);
        }
        const bool qok = qdiff <= 2e-3f * qmax + 1e-4f;
        std::printf("kllm backendtest: %s gemv max_diff=%.3e rel=%.3e %s\n",
                    qi == 0 ? "q4_k" : "q6_k", qdiff, qdiff / qmax,
                    qok ? "PASS" : "FAIL");
        if (!qok) return 1;
      }
      for (int ii = 0; ii < 4; ++ii) {
        const GGMLType it = ii == 0 ? GGMLType::IQ4_XS :
                            ii == 1 ? GGMLType::IQ2_XS :
                            ii == 2 ? GGMLType::IQ2_XXS : GGMLType::IQ3_XXS;
        const uint64_t blk_bytes = ii == 0 ? 136 : ii == 1 ? 74 : ii == 2 ? 66 : 98;
        const uint64_t nr = 8, nc = 512;
        const uint64_t nb = nr * (nc / 256);
        std::vector<uint8_t> wb(nb * blk_bytes, 0);
        for (uint64_t b = 0; b < nb; ++b) {
          uint8_t* blk = &wb[b * blk_bytes];
          const uint16_t d = fp32_to_fp16(0.01f + 0.002f * (float)(b % 7));
          blk[0] = (uint8_t)(d & 0xff); blk[1] = (uint8_t)(d >> 8);
          for (uint64_t i = 2; i < blk_bytes; ++i)
            blk[i] = (uint8_t)((b * 29 + i * 13 + 5) & 0xff);
          if (ii == 0) {
            for (int i = 0; i < 8; ++i) blk[4 + i] = (uint8_t)((b + i) & 0xff);
          }
        }
        std::vector<float> xv(nc), yv(nr, 0.0f), yref(nr, 0.0f), wf(nr * nc);
        for (uint64_t k = 0; k < nc; ++k)
          xv[k] = (float)((int)(k % 13) - 6) * 0.125f;
        dequantize(it, wb.data(), wf.data(), nr * nc);
        for (uint64_t r = 0; r < nr; ++r)
          for (uint64_t k = 0; k < nc; ++k)
            yref[r] += wf[r * nc + k] * xv[k];
        std::unique_ptr<Buffer> wqb = be->alloc(wb.size());
        std::unique_ptr<Buffer> yqb = be->alloc(yv.size() * sizeof(float));
        be->copy_to_device(*wqb, wb.data(), wb.size());
        be->matvec(it, *wqb, xv.data(), *yqb, nr, nc);
        be->copy_to_host(yv.data(), *yqb, yv.size() * sizeof(float));
        float idiff = 0.0f, imax = 1e-9f;
        for (uint64_t r = 0; r < nr; ++r) {
          float dd = std::fabs(yv[r] - yref[r]);
          if (dd > idiff) idiff = dd;
          if (std::fabs(yref[r]) > imax) imax = std::fabs(yref[r]);
        }
        const bool iok = idiff <= 5e-3f * imax + 1e-4f;
        const char* iname = ii == 0 ? "iq4_xs" : ii == 1 ? "iq2_xs" :
                            ii == 2 ? "iq2_xxs" : "iq3_xxs";
        std::printf("kllm backendtest: %s gemv max_diff=%.3e rel=%.3e %s\n",
                    iname, idiff, idiff / imax, iok ? "PASS" : "FAIL");
        if (!iok) return 1;
      }
      if (be->has_matvec(GGMLType::NVFP4)) {
        const uint64_t nr = 8, nc = 256;
        const uint64_t nb = nr * (nc / 64);
        std::vector<uint8_t> wb(nb * 36);
        for (uint64_t b = 0; b < nb; ++b) {
          uint8_t* blk = &wb[b * 36];
          blk[0] = (uint8_t)(0x38 + (b & 3));
          blk[1] = (uint8_t)(0x3c + (b & 1));
          blk[2] = (uint8_t)(0x40 + (b & 3));
          blk[3] = (uint8_t)(0x44 + (b & 1));
          for (int i = 0; i < 32; ++i)
            blk[4 + i] = (uint8_t)(((b * 7 + i * 5) & 0x0f) |
                ((((b * 3 + i * 11 + 2) & 0x0f)) << 4));
        }
        std::vector<float> xv(nc), yv(nr, 0.0f), yref(nr, 0.0f);
        std::vector<float> wf(nr * nc);
        for (uint64_t k = 0; k < nc; ++k)
          xv[k] = (float)((int)(k % 13) - 6) * 0.125f;
        dequantize(GGMLType::NVFP4, wb.data(), wf.data(), nr * nc);
        for (uint64_t r = 0; r < nr; ++r)
          for (uint64_t k = 0; k < nc; ++k)
            yref[r] += wf[r * nc + k] * xv[k];
        std::unique_ptr<Buffer> wnb = be->alloc(wb.size());
        std::unique_ptr<Buffer> ynb = be->alloc(yv.size() * sizeof(float));
        be->copy_to_device(*wnb, wb.data(), wb.size());
        be->matvec(GGMLType::NVFP4, *wnb, xv.data(), *ynb, nr, nc);
        be->copy_to_host(yv.data(), *ynb, yv.size() * sizeof(float));
        float ndiff = 0.0f;
        for (uint64_t r = 0; r < nr; ++r) {
          const float d = std::fabs(yv[r] - yref[r]);
          if (d > ndiff) ndiff = d;
        }
        std::printf("kllm backendtest: nvfp4 gemv max_diff=%.3e %s\n", ndiff,
                    ndiff <= 1e-3f ? "PASS" : "FAIL");
        if (ndiff > 1e-3f) return 1;
      }
      {
        const uint64_t nr = 1, nc = 256;
        std::vector<float> xv(nc), gv(nc), yv(nc, 0.0f), yref(nc, 0.0f);
        for (uint64_t i = 0; i < nc; ++i) {
          xv[i] = (float)((int)(i % 11) - 5) * 0.25f;
          gv[i] = 1.0f + (float)(i % 5) * 0.125f;
        }
        double ss = 0.0;
        for (uint64_t i = 0; i < nc; ++i) ss += (double)xv[i] * xv[i];
        const float inv = 1.0f / std::sqrt((float)(ss / (double)nc) + 1e-5f);
        for (uint64_t i = 0; i < nc; ++i) yref[i] = xv[i] * inv * gv[i];
        std::unique_ptr<Buffer> bx = be->alloc(nc * sizeof(float));
        std::unique_ptr<Buffer> bg = be->alloc(nc * sizeof(float));
        std::unique_ptr<Buffer> by = be->alloc(nc * sizeof(float));
        be->copy_to_device(*bx, xv.data(), nc * sizeof(float));
        be->copy_to_device(*bg, gv.data(), nc * sizeof(float));
        be->rms_norm_grouped(static_cast<const float*>(bx->data()),
                             static_cast<const float*>(bg->data()),
                             static_cast<float*>(by->data()), 1, (uint32_t)nc,
                             1e-5f, 1);
        be->synchronize();
        be->copy_to_host(yv.data(), *by, nc * sizeof(float));
        float rdiff = 0.0f;
        for (uint64_t i = 0; i < nc; ++i) {
          const float d = std::fabs(yv[i] - yref[i]);
          if (d > rdiff) rdiff = d;
        }
        std::printf("kllm backendtest: rmsnorm max_diff=%.3e %s\n", rdiff,
                    rdiff <= 1e-3f ? "PASS" : "FAIL");
        if (rdiff > 1e-3f) return 1;
      }
      return 0;
    } catch (const std::exception& e) {
      std::printf("kllm backendtest: FAIL %s\n", e.what());
      return 1;
    }
  }
  if (argc >= 2 && std::string(argv[1]) == "musabw") {
    return musa_bench_driver(argc - 2, argv + 2);
  }
  if (argc >= 2 && std::string(argv[1]) == "gpuprobe") {
    return musa_probe_driver(argc - 2, argv + 2);
  }
  if (argc >= 2 && std::string(argv[1]) == "membw") {
    uint64_t mb = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 512;
    int th = argc > 3 ? std::atoi(argv[3]) : 0;
    if (th > 0) set_cpu_matvec_threads(th);
    cpu_membw_probe(mb << 20, 3);
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--model") model_path = next();
    else if (a == "--fetch") fetch_addr = next();
    else if (a == "--stdin-gguf") {
      const size_t size = stdin_gguf_size(next());
      if (stdin_bytes || !size) {
        std::fprintf(stderr, "kllm: expected a single --stdin-gguf BYTES (decimal, at least 24)\n");
        return 2;
      }
      stdin_bytes = size;
    } else if (a == "--prompt" || a == "-p") prompt = next();
    else if (a == "--tokens" || a == "-n") max_tokens = std::atoi(next());
    else if (a == "--ctx") {
      ctx = static_cast<uint32_t>(std::strtoul(next(), nullptr, 10));
      ctx_set = true;
    }
    else if (a == "--temp") scfg.temp = std::strtof(next(), nullptr);
    else if (a == "--top-p") scfg.top_p = std::strtof(next(), nullptr);
    else if (a == "--top-k") scfg.top_k = static_cast<uint32_t>(std::strtoul(next(), nullptr, 10));
    else if (a == "--seed") scfg.seed = std::strtoull(next(), nullptr, 10);
    else if (a == "--system") system_prompt = next();
    else if (a == "--cubin") cubin_path = next();
    else if (a == "--backend") backend_name = next();
    else if (a == "--musa-split") {
      const int v = std::atoi(next());
      if (v >= 0) set_musa_expert_split(v);
    }
    else if (a == "--musa-mask") {
      set_musa_group_mask(std::atoi(next()));
    }
    else if (a == "--threads" || a == "-t") {
      const int v = std::atoi(next());
      if (v > 0) set_cpu_matvec_threads(v);
    }
    else if (a == "--shard" || a == "--ple-shard") extra_shards.push_back(next());
    else if (a == "--cache-mb") cache_mb = std::strtoll(next(), nullptr, 10);
    else if (a == "--pool-config") pool_config = next();
    else if (a == "--pack") pack_path = next();
    else if (a == "--kv-pool-blocks") {
      kv_pool_blocks = std::strtoll(next(), nullptr, 10);
    }
    else if (a == "--prefetch") prefetch_depth = std::atoi(next());
    else if (a == "--preload") preload = true;
    else if (a == "--pack-routed") pack_routed_flag = true;
    else if (a == "--ple-cache") ple_cache_flag = true;
    else if (a == "--no-preload") preload = false;
    else if (a == "--profile" || a == "-P") { profile = true; set_cpu_matvec_profile(true); }
    else if (a == "--host-route") host_route = true;
    else if (a == "--raw") raw = true;
    else if (a == "--q8-1") setenv("KLLM_Q8_1", "1", 1);
    else if (a == "--q4k-r8s1") setenv("KLLM_Q4K_R8S1", "1", 1);
    else if (a == "--fused3") setenv("KLLM_FUSED3", "1", 1);
    else if (a == "--setenv") {
      const char* name = next();
      const char* value = next();
      setenv(name, value, 1);
    }
    else if (a == "--no-fused3") setenv("KLLM_NO_FUSED3", "1", 1);
    else if (a == "--ignore-eos") ignore_eos = true;
    else if (a == "--show-tokens") show_tokens = true;
    else if (a == "--quiet") quiet = true;
    else if (a == "-h" || a == "--help") {
      std::printf("usage: kllm <model.gguf> [--prompt TEXT] [--tokens N] [--ctx N] "
                  "[--temp F] [--top-p F] [--top-k N] [--seed N] [--raw] "
                  "[--ignore-eos] [--cubin PATH] [--backend kuda|cpu] [--fetch HOST:PORT]\n"
                  "       kllm --stdin-gguf BYTES --prompt TEXT [options]\n"
                  "       qwen4exp: [--shard PATH] [--pool-config PATH] [--cache-mb N] "
                  "[--kv-pool-blocks N] [--pack PATH] [--preload] [--prefetch N]\n");
      return 0;
    } else if (!a.empty() && a[0] != '-') {
      if (model_path.empty()) model_path = a;
      else {
        std::fprintf(stderr, "unexpected argument %s\n", a.c_str());
        return 2;
      }
    } else {
      std::fprintf(stderr, "unknown argument %s\n", a.c_str());
      return 2;
    }
  }
  // The in-memory file registry borrows the buffer. Keep it alive until the
  // tokenizer, engine and backend have all been destroyed.
  std::unique_ptr<uint8_t, void (*)(void*)> image(static_cast<uint8_t*>(nullptr), &std::free);
  uint64_t image_size = stdin_bytes;
  if (stdin_bytes) {
    if (!model_path.empty() || !fetch_addr.empty() || !extra_shards.empty() || !pack_path.empty()) {
      std::fprintf(stderr, "kllm: --stdin-gguf cannot be combined with a path, fetch, shards or pack\n");
      return 2;
    }
    if (prompt.empty()) {
      std::fprintf(stderr, "kllm: --stdin-gguf requires --prompt TEXT or -p TEXT\n");
      return 2;
    }
    image.reset(static_cast<uint8_t*>(std::malloc(stdin_bytes)));
    if (!image) {
      std::fprintf(stderr, "kllm: cannot allocate %zu bytes for GGUF\n", stdin_bytes);
      return 1;
    }
    if (!read_stdin_gguf(image.get(), stdin_bytes)) return 1;
  }
#if !defined(__ewokos__)
  if (!fetch_addr.empty()) {
    if (!model_path.empty()) {
      std::fprintf(stderr, "kllm: use either a model path or --fetch\n");
      return 2;
    }
    image.reset(fetch_model_to_memory(fetch_addr, &image_size));
    if (!image) return 1;
  }
#else
  if (!fetch_addr.empty()) {
    std::fprintf(stderr, "kllm: --fetch is not supported on EwokOS\n");
    return 2;
  }
#endif

  if (image) {
    model_path = "mem://model.gguf";
    register_memory_file(model_path, image.get(), image_size);
  }
  if (model_path.empty()) {
    std::fprintf(stderr, "kllm: model path required (pass it as the first argument or --model)\n");
    return 2;
  }

  std::vector<std::string> shards;
  shards.push_back(model_path);
  for (const std::string& s : extra_shards) shards.push_back(s);

  std::string arch;
  {
    const GGUFSet peek = GGUFSet::open(shards);
    if (stdin_bytes) {
      if (peek.meta_u64("split.count", 1) > 1 || peek.tensors().empty()) {
        std::fprintf(stderr, "kllm: --stdin-gguf requires a single, complete GGUF\n");
        return 2;
      }
      for (const auto& t : peek.tensors()) {
        if (t.file_offset > stdin_bytes || t.nbytes > stdin_bytes - t.file_offset) {
          std::fprintf(stderr, "kllm: truncated tensor in stdin GGUF: %s\n", t.name.c_str());
          return 1;
        }
      }
    }
    arch = peek.meta_str("general.architecture", "");
  }
  set_cpu_matvec_profile(profile);
  const Tokenizer tk = Tokenizer::load(shards);
  if (arch == "qwen4exp") {
    if (!stdin_bytes && extra_shards.empty()) {
      const size_t slash = model_path.find_last_of('/');
      const std::string dir = slash == std::string::npos ? std::string() : model_path.substr(0, slash + 1);
      const std::string base = slash == std::string::npos ? model_path : model_path.substr(slash + 1);
      const std::string cand = dir + "ngram-" + base;
      if (file_exists(cand)) {
        shards.push_back(cand);
      } else {
        const std::string tag = "-00001-of-00002.gguf";
        const size_t at = base.rfind(tag);
        if (at != std::string::npos) {
          const std::string alt = dir + base.substr(0, at) + "-00002-of-00002.gguf";
          if (file_exists(alt)) shards.push_back(alt);
        }
      }
    }
    if (!ctx_set) ctx = 8192;
    if (kv_pool_blocks < 0) kv_pool_blocks = 8192;
    LegacyOptions lopt;
    if (cache_mb >= 0) lopt.cache_bytes = static_cast<uint64_t>(cache_mb) << 20;
    lopt.pool_config = pool_config;
    lopt.pack_path = pack_path;
    lopt.kv_pool_blocks = static_cast<uint32_t>(kv_pool_blocks);
    lopt.prefetch_depth = prefetch_depth;
    lopt.preload = preload;
    lopt.profile = profile;
    lopt.host_route = host_route;
    lopt.ple_cache = ple_cache_flag;
    lopt.pack_routed = pack_routed_flag;
    return run_qwen4(shards, tk, prompt, system_prompt, raw, max_tokens, ctx, ignore_eos,
                     show_tokens, quiet, scfg, backend_name, cubin_path, lopt);
  }

  std::printf("loading %s ...\n", model_path.c_str());
  std::fflush(stdout);
  const double t_load = now_ms();
  DenseOptions dopt;
  dopt.n_ctx = ctx;
  std::unique_ptr<Backend> be;
  DenseEngine engine(shards, dopt);
  const DenseConfig& cfg = engine.config();
  std::printf("model: %u layers, embd %u, heads %u/%u x %u, ff %u, vocab %u, ctx %u, "
              "tied_head %d, rope %s\n",
              cfg.n_layer, cfg.n_embd, cfg.n_head, cfg.n_head_kv, cfg.head_dim, cfg.n_ff,
              cfg.n_vocab, cfg.n_ctx, (int)cfg.tied_output,
              cfg.has_rope_freqs ? "scaled" : "plain");

  if (backend_name == "kuda") be = make_kuda_backend(cubin_path.c_str());
  else if (backend_name == "musa") be = make_musa_backend();
  else be = make_cpu_backend();
  if (!be) {
    std::fprintf(stderr, "kllm: backend '%s' unavailable\n", backend_name.c_str());
    return 1;
  }
  std::printf("device: %s\n", be->describe().c_str());
  {
    uint64_t free_b = 0, total_b = 0;
    be->memory_info(&free_b, &total_b);
    if (total_b) {
      std::printf("memory: %.1f / %.1f MiB free\n", free_b / 1048576.0, total_b / 1048576.0);
    }
  }

  const double t_up = now_ms();
  engine.preload(*be);
  std::printf("uploaded %.3f GiB in %llu tensors (%.1f ms)\n",
              engine.uploaded_bytes() / 1073741824.0,
              static_cast<unsigned long long>(engine.uploaded_tensors()), now_ms() - t_up);
  std::printf("ready in %.1f ms\n", now_ms() - t_load);
  std::fflush(stdout);

  if (const char* ab = std::getenv("KLLM_AB")) {
    static const char* kVars[] = {
      "KLLM_NO_SPLIT","KLLM_GATE_STD","KLLM_GATE_SEP","KLLM_GATE_2P",
      "KLLM_GATE_SEQ","KLLM_GATE_SEQ2","KLLM_GATE_FUSE2","KLLM_UPFUSE",
      "KLLM_QKV_CFG","KLLM_QKV3P","KLLM_QKV3P_GEOM","KLLM_QKV_SEP",
      "KLLM_NO_FUSED3","KLLM_NO_ROPEQK","KLLM_ROPE_CS","KLLM_ATTN2P",
      "KLLM_RMS_BLK","KLLM_Q6M_CFG","KLLM_Q4M_CFG","KLLM_Q6RES_CFG",
      "KLLM_Q6SHX","KLLM_Q6SHX64","KLLM_Q6R2","KLLM_Q6NOX","KLLM_Q6LD",
      "KLLM_NO_LAYERS","KLLM_NO_HEAD","KLLM_REPEAT_HEAD","KLLM_REPEAT_QKV",
      "KLLM_REPEAT_GATE","KLLM_SKIP_QKV","KLLM_SKIP_QK","KLLM_SKIP_ATTN",
      "KLLM_SKIP_O","KLLM_SKIP_GATE","KLLM_SKIP_DOWN","KLLM_SKIP_VQ6",
      "KLLM_PACK16_GEN","KLLM_PACK16_I16","KLLM_PACK16_I1664","KLLM_RES_SHX",
      "KLLM_BW_PROBE","KLLM_BW_BYTES","KLLM_BW_REPS","KLLM_FUSED_LLAMA",
      "KLLM_HEAD16_OFF","KLLM_V6_SEP","KLLM_ONE_DB","KLLM_FUSED_BACK","KLLM_FLUSH_MODE",
      "KLLM_GATE_GRID","KLLM_ORDER_MODE","KLLM_NO_FLUSH","KLLM_DISP_CTRL",
      "KLLM_FUSED_OG","KLLM_FUSED_OFF","KLLM_HEAD_CFG","KLLM_NO_SHADOW","KLLM_OG_CFG","KLLM_OG_NOBAR","KLLM_HEAD_V","KLLM_Q6RES_V","KLLM_ATTN_O_OFF","KLLM_AOF_BLK","KLLM_RES_CFG","KLLM_Q6RES_HW","KLLM_SKIP_Q6DOWN","KLLM_SKIP_Q4DOWN","KLLM_DUMMY_REPS","KLLM_GATE_DOWN","KLLM_ATTN32","KLLM_Q4RES2","KLLM_SKIP_QKV_V6","KLLM_SKIP_QKV_V4","KLLM_GATE_BLK","KLLM_ATTN_O_ON",
    };
    std::string spec(ab);
    setenv("KLLM_DYN_ENV", "1", 1);
    {
      std::vector<uint32_t> wid(240);
      for (const char* v : kVars) unsetenv(v);
      engine.reset();
      engine.decode_argmax_batch(*be, 128000, 240, wid.data());
      be->synchronize();
    }
    size_t pos = 0;
    while (pos <= spec.size()) {
      size_t semi = spec.find(';', pos);
      std::string cfg = spec.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
      for (const char* v : kVars) unsetenv(v);
      size_t cp = 0;
      while (cp < cfg.size()) {
        size_t cm = cfg.find(',', cp);
        std::string tok = cfg.substr(cp, cm == std::string::npos ? std::string::npos : cm - cp);
        size_t eq = tok.find('=');
        if (eq != std::string::npos)
          setenv(tok.substr(0, eq).c_str(), tok.substr(eq + 1).c_str(), 1);
        if (cm == std::string::npos) break;
        cp = cm + 1;
      }
      engine.reset();
      std::vector<uint32_t> ids(120);
      uint32_t t = 128000;
      for (int w = 0; w < 3; ++w) t = engine.decode_argmax(*be, t);
      engine.reset();
      be->synchronize();
      const double t0 = now_ms();
      engine.decode_argmax_batch(*be, 128000, 120, ids.data());
      be->synchronize();
      const double dt = now_ms() - t0;
      std::printf("AB %-42s %.3f ms/tok %.2f tok/s\n", cfg.c_str(), dt / 120.0,
                  120000.0 / dt);
      std::fflush(stdout);
      if (semi == std::string::npos) break;
      pos = semi + 1;
    }
    return 0;
  }
  if (prompt.empty()) {
    char buf[4096];
    std::printf("> ");
    std::fflush(stdout);
    if (!std::fgets(buf, sizeof(buf), stdin)) return 0;
    size_t n = std::strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    prompt = buf;
  }

  std::string text;
  if (raw) {
    text = prompt;
  } else {
    text = render_prompt(cfg.arch, tk, system_prompt, prompt);
  }
  std::vector<uint32_t> ids = tk.encode(text);
  if (ids.empty()) {
    std::fprintf(stderr, "kllm: prompt produced no tokens\n");
    return 2;
  }
  if (ids.size() + static_cast<size_t>(max_tokens) + 1 > cfg.n_ctx) {
    std::fprintf(stderr, "kllm: prompt (%zu tokens) + %d exceeds ctx %u\n", ids.size(),
                 max_tokens, cfg.n_ctx);
    return 2;
  }
  if (show_tokens) {
    std::printf("[%zu prompt tokens]", ids.size());
    for (uint32_t id : ids) std::printf(" %u", id);
    std::printf("\n");
  }
  std::printf("prompt tokens: %zu\n", ids.size());
  std::fflush(stdout);

  const std::vector<uint32_t> stops = find_stop_ids(tk);
  const bool greedy = scfg.temp == 0.0f;
  Sampler sampler(scfg);
  std::vector<float> logits(cfg.n_vocab);
  std::vector<uint32_t> history;
  history.reserve(ids.size() + static_cast<size_t>(max_tokens));

  if (const char* w = std::getenv("KLLM_WARMUP")) {
    const int wn = std::atoi(w);
    if (wn > 0 && greedy) {
      const double tw = now_ms();
      uint32_t wt = ids.back();
      bool wpref = ids.size() >= 2 &&
                   engine.prefill_argmax(*be, ids.data(), static_cast<uint32_t>(ids.size()), &wt);
      if (!wpref) {
        for (size_t i = 0; i + 1 < ids.size(); ++i)
          engine.decode(*be, ids[i], nullptr);
        wt = engine.decode_argmax(*be, ids.back());
      }
      for (int i = 0; i < wn; ++i) wt = engine.decode_argmax(*be, wt);
      engine.reset();
      be->synchronize();
      std::fprintf(stderr, "warmup: prefill + %d decode tokens in %.1f ms\n",
                   wn, now_ms() - tw);
    }
  }
  // Prefill: every token except the last runs with the head skipped.
  const double t_pre0 = now_ms();
  uint32_t next = 0;
  bool fast_pref = false;
  if (greedy && ids.size() >= 2) {
    if (engine.prefill_argmax(*be, ids.data(), static_cast<uint32_t>(ids.size()), &next)) {
      for (uint32_t id : ids) history.push_back(id);
      fast_pref = true;
    }
  }
  if (!fast_pref) {
    for (size_t i = 0; i + 1 < ids.size(); ++i) {
      engine.decode(*be, ids[i], nullptr);
      history.push_back(ids[i]);
    }
    if (greedy) {
      next = engine.decode_argmax(*be, ids.back());
    } else {
      engine.decode(*be, ids.back(), logits.data());
      next = sampler.sample(logits.data(), cfg.n_vocab, history);
    }
    history.push_back(ids.back());
  }
  const double prefill_ms = now_ms() - t_pre0;

  be->warmup_gpu();
  std::vector<uint32_t> out_ids;
  const double t_dec0 = now_ms();
  double decode_ms = 0.0;
  bool batched = false;
  if (greedy && quiet && ignore_eos && max_tokens > 1 && ids.size() + 2 <= cfg.n_ctx) {
    out_ids.push_back(next);
    history.push_back(next);
    uint32_t remain = static_cast<uint32_t>(max_tokens - 1);
    const uint32_t ctx_left = cfg.n_ctx - static_cast<uint32_t>(ids.size()) - 1u;
    if (remain > ctx_left) remain = ctx_left;
    if (remain == 0) {
      batched = true;
    } else {
      std::vector<uint32_t> chain(remain);
      bool ql = std::getenv("KLLM_LOOKUP") &&
                engine.decode_argmax_lookup(*be, next, remain, chain.data(),
                                            ids.data(),
                                            static_cast<uint32_t>(ids.size()));
      if (ql || engine.decode_argmax_batch(*be, next, remain, chain.data())) {
        for (uint32_t id : chain) {
          out_ids.push_back(id);
          history.push_back(id);
        }
        batched = true;
      } else {
        out_ids.clear();
        history.pop_back();
      }
    }
  }
  if (!batched) {
    for (int step = 0; step < max_tokens; ++step) {
      if (!ignore_eos && is_stop(next, stops)) break;
      out_ids.push_back(next);
      history.push_back(next);
      if (!quiet) {
        std::vector<uint32_t> one;
        one.push_back(next);
        const std::string piece = tk.decode(one);
        std::fputs(piece.c_str(), stdout);
        std::fflush(stdout);
      }
      if (step + 1 >= max_tokens) break;
      if (engine.pos() + 2 > cfg.n_ctx) break;
      if (greedy) {
        next = engine.decode_argmax(*be, next);
      } else {
        engine.decode(*be, next, logits.data());
        next = sampler.sample(logits.data(), cfg.n_vocab, history);
      }
    }
  }
  decode_ms = now_ms() - t_dec0;
  if (!quiet) std::printf("\n");
  if (quiet) {
    const std::string reply = tk.decode(out_ids);
    std::printf("%s\n", reply.c_str());
  }
  const double pre_tps = prefill_ms > 0.0
                             ? static_cast<double>(ids.size()) * 1000.0 / prefill_ms
                             : 0.0;
  const double dec_tps = decode_ms > 0.0
                             ? static_cast<double>(out_ids.size()) * 1000.0 / decode_ms
                             : 0.0;
  std::printf("prefill: %zu tokens in %.1f ms (%.2f tok/s)\n", ids.size(), prefill_ms, pre_tps);
  std::printf("decode: %zu tokens in %.1f ms (%.2f tok/s, %.2f ms/token)\n", out_ids.size(),
              decode_ms, dec_tps, out_ids.empty() ? 0.0 : decode_ms / out_ids.size());
  if (std::getenv("KLLM_PRINT_TOKENS")) {
    std::printf("tokens:");
    for (uint32_t id : out_ids) std::printf(" %u", id);
    std::printf("\n");
  }
  if (const char* abenv = std::getenv("KLLM_AB_ENV")) {
    /* both arms inside one process: every module load costs Adreno program
       slots, so the A/B must not pay for a second backend.  KLLM_AB_ENV names
       the variable that switches the path off, KLLM_AB_SEG the token count. */
    const char* abn = std::getenv("KLLM_AB_SEG");
    const int seg = abn && std::atoi(abn) > 0 ? std::atoi(abn) : 64;
    /* explicit values for the two arms ("-" = unset), so an enable-switch and
       a disable-switch variable are both unambiguous */
    const char* ab_on = std::getenv("KLLM_AB_ON");
    const char* ab_off = std::getenv("KLLM_AB_OFF");
    double sum_on = 0.0, sum_off = 0.0;
    int n_on = 0, n_off = 0;
    for (int phase = 0; phase < 6; ++phase) {
      const bool on = (phase % 2) == 0;
      const char* v = on ? (ab_on ? ab_on : "-") : (ab_off ? ab_off : "-");
      if (std::strcmp(v, "-") == 0) unsetenv(abenv);
      else setenv(abenv, v, 1);
      engine.reset();
      uint32_t t = 0;
      for (size_t i = 0; i < ids.size(); ++i) {
        const bool last = i + 1 == ids.size();
        if (last) t = engine.decode_argmax(*be, ids[i]);
        else engine.decode(*be, ids[i], nullptr);
      }
      const double t0 = now_ms();
      uint32_t h = 2166136261u;
      for (int s = 0; s < seg; ++s) {
        t = engine.decode_argmax(*be, t);
        h = (h ^ t) * 16777619u;
      }
      const double dt = now_ms() - t0;
      std::printf("ab[%s] %s: %d tokens in %.1f ms (%.2f tok/s, %.2f ms/token) "
                  "tokenhash=%08x\n", abenv,
                  on ? "on " : "off", seg, dt, seg * 1000.0 / dt, dt / seg, h);
      std::fflush(stdout);
      if (phase >= 2) {
        if (on) { sum_on += dt; ++n_on; } else { sum_off += dt; ++n_off; }
      }
    }
    unsetenv(abenv);
    std::printf("ab[%s] mean on %.2f ms/token, off %.2f ms/token\n", abenv,
                n_on ? sum_on / n_on / seg : 0.0, n_off ? sum_off / n_off / seg : 0.0);
    std::fflush(stdout);
  }
  cpu_matvec_print_profile();
  return 0;
}
