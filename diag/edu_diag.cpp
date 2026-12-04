// -----------------------------------------------------------------------------
// edu_diag - C++17 diagnostic suite for the edu_pci driver
//
//   edu_diag [--all | --dev /dev/eduN] [--quick] [--seed N] [--iters N]
//   edu_diag --hotplug [--dev /dev/eduN]
//
// Every check prints one structured line that the host-side runner parses:
//   EDU-TEST {"test":"dma","dev":"edu0","status":"PASS","ms":812.4,"detail":"..."}
// and the run ends with an EDU-SUMMARY line. Exit status 0 = all passed.
// -----------------------------------------------------------------------------
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "edu_ioctl.h"

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

// ----------------------------------------------------------------------------- utilities
struct Failure : std::runtime_error {
  using std::runtime_error::runtime_error;
};

inline std::string fmt(const char* s) { return s; }

template <typename... A>
std::string fmt(const char* f, A... a) {
  char b[512];
  std::snprintf(b, sizeof b, f, a...);
  return b;
}

#define CHECK(cond, ...)                                       \
  do {                                                         \
    if (!(cond)) throw Failure(fmt(__VA_ARGS__));              \
  } while (0)

std::string json_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (static_cast<unsigned char>(c) >= 0x20) o += c;
  }
  return o;
}

std::string read_text(const fs::path& p) {
  std::ifstream f(p);
  if (!f) throw Failure(fmt("cannot read %s", p.c_str()));
  std::stringstream ss;
  ss << f.rdbuf();
  std::string s = ss.str();
  while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
  return s;
}

std::vector<uint8_t> read_bytes(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

uint64_t read_u64(const fs::path& p) { return std::stoull(read_text(p), nullptr, 0); }

struct Stats {
  std::vector<double> v;
  void add(double x) { v.push_back(x); }
  std::string summary(const char* unit) {
    if (v.empty()) return "n=0";
    std::sort(v.begin(), v.end());
    double avg = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    double p99 = v[std::min(v.size() - 1, static_cast<size_t>(v.size() * 0.99))];
    return fmt("n=%zu min=%.1f%s avg=%.1f%s p99=%.1f%s", v.size(), v.front(), unit, avg, unit,
               p99, unit);
  }
};

// ----------------------------------------------------------------------------- device handle
class Edu {
 public:
  explicit Edu(std::string path) : path_(std::move(path)) {
    fd_ = ::open(path_.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) throw Failure(fmt("open(%s): %s", path_.c_str(), std::strerror(errno)));
    name_ = fs::path(path_).filename();
  }
  ~Edu() {
    if (fd_ >= 0) ::close(fd_);
  }
  Edu(const Edu&) = delete;
  Edu& operator=(const Edu&) = delete;

  int fd() const { return fd_; }
  const std::string& name() const { return name_; }
  fs::path pci_dir() const { return fs::canonical(fs::path("/sys/class/misc") / name_ / "device"); }

  // Returns 0 or -errno; never throws, so error-path tests can inspect errno.
  template <typename T>
  int ioc(unsigned long cmd, T* arg) const {
    return ::ioctl(fd_, cmd, arg) == 0 ? 0 : -errno;
  }
  edu_info info() const {
    edu_info i{};
    int r = ioc(EDU_IOC_INFO, &i);
    if (r) throw Failure(fmt("EDU_IOC_INFO: %s", std::strerror(-r)));
    return i;
  }

 private:
  std::string path_, name_;
  int fd_ = -1;
};

// ----------------------------------------------------------------------------- reporting
int g_pass = 0, g_fail = 0;

void report(const std::string& test, const std::string& dev, bool ok, double ms,
            const std::string& detail) {
  (ok ? g_pass : g_fail)++;
  std::printf("EDU-TEST {\"test\":\"%s\",\"dev\":\"%s\",\"status\":\"%s\",\"ms\":%.1f,\"detail\":\"%s\"}\n",
              test.c_str(), dev.c_str(), ok ? "PASS" : "FAIL", ms, json_escape(detail).c_str());
  std::fflush(stdout);
}

void run(const std::string& test, const std::string& dev, const std::function<std::string()>& fn) {
  // Announce the test first: if the kernel or the VM dies inside it, the
  // host-side runner can still say which check was running.
  std::printf("EDU-START %s %s\n", test.c_str(), dev.c_str());
  std::fflush(stdout);
  auto t0 = Clock::now();
  bool ok = true;
  std::string detail;
  try {
    detail = fn();
  } catch (const std::exception& e) {
    ok = false;
    detail = e.what();
  }
  double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  report(test, dev, ok, ms, detail);
}

uint32_t fact_mod32(uint32_t n) {
  uint32_t r = 1;
  while (n > 0) r *= n--;
  return r;
}

// ----------------------------------------------------------------------------- tests
struct Ctx {
  std::mt19937 rng;
  bool quick;
  int iters;
};

std::string t_pci_config(Edu& e) {
  fs::path dir = e.pci_dir();
  auto cfg = read_bytes(dir / "config");
  CHECK(cfg.size() >= 64, "config space only %zu bytes", cfg.size());
  auto r16 = [&](size_t o) { return static_cast<uint16_t>(cfg[o] | cfg[o + 1] << 8); };
  auto r32 = [&](size_t o) { return static_cast<uint32_t>(r16(o) | r16(o + 2) << 16); };

  CHECK(r16(0x00) == 0x1234 && r16(0x02) == 0x11e8, "IDs %04x:%04x", r16(0), r16(2));
  uint32_t class_rev = r32(0x08);
  CHECK((class_rev >> 8) == 0x00ff00, "class %06x", class_rev >> 8);
  uint16_t cmd = r16(0x04);
  CHECK(cmd & 0x2, "memory space decoding disabled (command %#06x)", cmd);
  CHECK(cmd & 0x4, "bus mastering disabled - DMA impossible (command %#06x)", cmd);
  uint32_t bar0 = r32(0x10);
  CHECK((bar0 & 1) == 0, "BAR0 is an I/O BAR");

  // BAR size from sysfs 'resource' (line 0: start end flags)
  std::istringstream res(read_text(dir / "resource"));
  uint64_t start = 0, end = 0;
  res >> std::hex >> start >> end;
  uint64_t size = end - start + 1;
  CHECK(size == 1u << 20, "BAR0 size %#llx", static_cast<unsigned long long>(size));

  // Walk the capability list looking for MSI (0x05)
  bool has_msi = false, msi_on = false;
  int hops = 0;
  if (r16(0x06) & 0x10) {
    for (uint8_t p = cfg[0x34] & 0xfc; p && hops < 48; p = cfg[p + 1] & 0xfc, ++hops) {
      if (cfg[p] == 0x05) {
        has_msi = true;
        msi_on = r16(p + 2) & 1;
      }
    }
  }
  CHECK(has_msi, "no MSI capability in the capability list");
  std::string mode = read_text(dir / "irq_mode");
  CHECK(mode == "msi" || mode == "intx", "sysfs irq_mode = '%s'", mode.c_str());
  CHECK((mode == "msi") == msi_on, "irq_mode=%s but MSI enable bit=%d", mode.c_str(), msi_on);
  std::string drv = fs::read_symlink(dir / "driver").filename();
  CHECK(drv == "edu_pci", "bound to driver '%s'", drv.c_str());
  return fmt("%s rev %02x, BAR0 [%#llx, 1 MiB], command %#06x, MSI cap %s, driver %s",
             dir.filename().c_str(), class_rev & 0xff, static_cast<unsigned long long>(start), cmd,
             msi_on ? "enabled" : "present/disabled", drv.c_str());
}

std::string t_identity(Edu& e) {
  edu_info i = e.info();
  CHECK((i.id & 0xff) == 0xed, "ID register %#010x", i.id);
  CHECK(i.bar0_len == 1u << 20, "bar0_len %llu", static_cast<unsigned long long>(i.bar0_len));
  CHECK(i.dma_buf_size == EDU_DMA_BUF_SIZE, "dma_buf_size %u", i.dma_buf_size);
  CHECK(i.dma_mask_bits == 28, "dma mask %u bits", i.dma_mask_bits);
  return fmt("id %#010x (v%u.%u), %s irq %u, DMA mask %u bits", i.id, i.id >> 24, (i.id >> 16) & 0xff,
             i.irq_mode ? "MSI" : "INTx", i.irq, i.dma_mask_bits);
}

std::string t_liveness(Edu& e, Ctx& c) {
  int n = c.quick ? 200 : 2000;
  for (int k = 0; k < n; ++k) {
    edu_liveness l{static_cast<uint32_t>(c.rng()), 0};
    int r = e.ioc(EDU_IOC_LIVENESS, &l);
    CHECK(r == 0, "ioctl: %s", std::strerror(-r));
    CHECK(l.out == ~l.in, "wrote %#x read %#x", l.in, l.out);
  }
  return fmt("%d writes, device returned ~value every time", n);
}

std::string t_mmio_mmap(Edu& e, Ctx& c) {
  edu_info i = e.info();
  void* p = ::mmap(nullptr, 4096, PROT_READ, MAP_SHARED, e.fd(), 0);
  CHECK(p != MAP_FAILED, "mmap: %s", std::strerror(errno));
  auto* regs = static_cast<volatile uint32_t*>(p);
  uint32_t id = regs[0];
  edu_liveness l{static_cast<uint32_t>(c.rng()), 0};
  e.ioc(EDU_IOC_LIVENESS, &l);
  uint32_t live = regs[1];
  ::munmap(p, 4096);
  CHECK(id == i.id, "BAR0[0] via mmap %#x != ioctl %#x", id, i.id);
  CHECK(live == ~l.in, "BAR0[4] via mmap %#x, expected %#x", live, ~l.in);

  // The mapping is read-only by contract: writable / executable maps are refused
  void* w = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, e.fd(), 0);
  int werr = errno;
  if (w != MAP_FAILED) ::munmap(w, 4096);
  CHECK(w == MAP_FAILED && werr == EPERM, "writable mmap: expected EPERM, got %s",
        w == MAP_FAILED ? std::strerror(werr) : "success");
  void* big = ::mmap(nullptr, (2u << 20), PROT_READ, MAP_SHARED, e.fd(), 0);
  int berr = errno;
  if (big != MAP_FAILED) ::munmap(big, 2u << 20);
  CHECK(big == MAP_FAILED && berr == EINVAL, "2 MiB mmap of a 1 MiB BAR not refused");
  return fmt("read-only BAR0 mapping: ID %#x and liveness agree with ioctl; RW map -> EPERM, oversize -> EINVAL", id);
}

std::string t_factorial(Edu& e, Ctx& c) {
  Stats lat;
  std::vector<uint32_t> ns;
  for (uint32_t n = 0; n <= 20; ++n) ns.push_back(n);
  int extra = c.quick ? 10 : 100;
  for (int k = 0; k < extra; ++k) ns.push_back(c.rng() % 2000);
  for (uint32_t n : ns) {
    edu_factorial f{n, 0, 0};
    int r = e.ioc(EDU_IOC_FACTORIAL, &f);
    CHECK(r == 0, "factorial(%u): %s", n, std::strerror(-r));
    CHECK(f.result == fact_mod32(n), "factorial(%u) = %#x, expected %#x", n, f.result, fact_mod32(n));
    lat.add(f.latency_ns / 1000.0);
  }
  edu_factorial big{EDU_FACT_MAX + 1, 0, 0};
  int r = e.ioc(EDU_IOC_FACTORIAL, &big);
  CHECK(r == -EINVAL, "n > EDU_FACT_MAX accepted (%s)", std::strerror(-r));
  return fmt("%zu results correct (12! = %u exact, larger n mod 2^32); IRQ latency %s", ns.size(),
             fact_mod32(12), lat.summary("us").c_str());
}

uint64_t proc_interrupts(unsigned irq) {
  std::ifstream f("/proc/interrupts");
  std::string line, want = std::to_string(irq) + ":";
  while (std::getline(f, line)) {
    std::istringstream ss(line);
    std::string tok;
    ss >> tok;
    if (tok != want) continue;
    uint64_t sum = 0, v;
    while (ss >> v) sum += v;
    return sum;
  }
  return 0;
}

std::string t_interrupts(Edu& e, Ctx& c) {
  edu_info i0 = e.info();
  fs::path dir = e.pci_dir();
  uint64_t sys0 = read_u64(dir / "irq_count"), proc0 = proc_interrupts(i0.irq);
  uint64_t spur0 = read_u64(dir / "spurious_irqs");
  int n = c.quick ? 50 : 300;
  Stats lat;
  for (int k = 0; k < n; ++k) {
    uint32_t v = (c.rng() & 0xfffffe00u) | 0x200u;  // never the factorial/DMA bits
    edu_irq q{v, 0, 0};
    int r = e.ioc(EDU_IOC_RAISE_IRQ, &q);
    CHECK(r == 0, "raise %#x: %s", v, std::strerror(-r));
    CHECK(q.seen == v, "raised %#x, handler saw %#x", v, q.seen);
    lat.add(q.latency_ns / 1000.0);
  }
  uint64_t sys1 = read_u64(dir / "irq_count"), proc1 = proc_interrupts(i0.irq);
  CHECK(sys1 - sys0 == static_cast<uint64_t>(n), "sysfs irq_count grew by %llu, expected %d",
        static_cast<unsigned long long>(sys1 - sys0), n);
  uint64_t spur1 = read_u64(dir / "spurious_irqs");
  CHECK(spur1 == spur0, "%llu spurious interrupts during the test (status bits left unacknowledged?)",
        static_cast<unsigned long long>(spur1 - spur0));
  CHECK(proc1 - proc0 >= static_cast<uint64_t>(n), "/proc/interrupts grew by %llu, expected >= %d",
        static_cast<unsigned long long>(proc1 - proc0), n);
  edu_irq bad{EDU_IRQ_RESERVED, 0, 0};
  int r = e.ioc(EDU_IOC_RAISE_IRQ, &bad);
  CHECK(r == -EINVAL, "reserved IRQ bits accepted");
  return fmt("%d interrupts raised and acknowledged (%s); sysfs +%llu, /proc/interrupts +%llu; latency %s",
             n, i0.irq_mode ? "MSI" : "INTx", static_cast<unsigned long long>(sys1 - sys0),
             static_cast<unsigned long long>(proc1 - proc0), lat.summary("us").c_str());
}

int dma(Edu& e, bool to_dev, void* buf, uint32_t len, uint32_t off, uint64_t* lat = nullptr) {
  edu_dma d{reinterpret_cast<uint64_t>(buf), len, off, 0};
  int r = e.ioc(to_dev ? EDU_IOC_DMA_TO_DEV : EDU_IOC_DMA_FROM_DEV, &d);
  if (lat) *lat = d.latency_ns;
  return r;
}

std::string t_dma(Edu& e, Ctx& c) {
  Stats lat;
  uint64_t bytes = 0;
  auto roundtrip = [&](const std::vector<uint8_t>& src, uint32_t off) {
    std::vector<uint8_t> back(src.size(), 0xcc);
    uint64_t l1 = 0, l2 = 0;
    int r = dma(e, true, const_cast<uint8_t*>(src.data()), src.size(), off, &l1);
    CHECK(r == 0, "DMA to device (len %zu off %u): %s", src.size(), off, std::strerror(-r));
    r = dma(e, false, back.data(), back.size(), off, &l2);
    CHECK(r == 0, "DMA from device (len %zu off %u): %s", src.size(), off, std::strerror(-r));
    auto mm = std::mismatch(src.begin(), src.end(), back.begin());
    CHECK(mm.first == src.end(), "data mismatch at byte %zu of %zu (offset %u): wrote %02x read %02x",
          static_cast<size_t>(mm.first - src.begin()), src.size(), off, *mm.first, *mm.second);
    lat.add(l1 / 1e6);
    lat.add(l2 / 1e6);
    bytes += 2 * src.size();
  };

  // Fixed patterns over the whole buffer
  std::vector<uint8_t> buf(EDU_DMA_BUF_SIZE);
  for (uint8_t pat : {0x00, 0xff, 0xa5, 0x5a}) {
    std::fill(buf.begin(), buf.end(), pat);
    roundtrip(buf, 0);
  }
  for (size_t k = 0; k < buf.size(); ++k) buf[k] = static_cast<uint8_t>(1u << (k % 8));  // walking one
  roundtrip(buf, 0);

  // Random length and offset, including 1-byte and boundary-touching transfers
  int n = c.quick ? 6 : 30;
  for (int k = 0; k < n; ++k) {
    uint32_t len = (k == 0) ? 1 : (k == 1) ? EDU_DMA_BUF_SIZE : 1 + c.rng() % EDU_DMA_BUF_SIZE;
    uint32_t off = (k == 1) ? 0 : (k == 2) ? EDU_DMA_BUF_SIZE - len : c.rng() % (EDU_DMA_BUF_SIZE - len + 1);
    std::vector<uint8_t> src(len);
    for (auto& b : src) b = static_cast<uint8_t>(c.rng());
    roundtrip(src, off);
  }

  // Device buffer persistence: two halves written separately, read as one
  std::vector<uint8_t> a(2048, 0x11), b(2048, 0x22), whole(4096);
  CHECK(dma(e, true, a.data(), 2048, 0) == 0 && dma(e, true, b.data(), 2048, 2048) == 0, "half writes failed");
  CHECK(dma(e, false, whole.data(), 4096, 0) == 0, "full read failed");
  CHECK(std::all_of(whole.begin(), whole.begin() + 2048, [](uint8_t v) { return v == 0x11; }) &&
            std::all_of(whole.begin() + 2048, whole.end(), [](uint8_t v) { return v == 0x22; }),
        "device buffer did not retain both halves");
  return fmt("%d round trips + persistence check, %llu bytes compared; per-transfer latency %s "
             "(edu completes DMA on a 100 ms model timer)",
             n + 5, static_cast<unsigned long long>(bytes), lat.summary("ms").c_str());
}

std::string t_error_paths(Edu& e) {
  std::vector<uint8_t> buf(EDU_DMA_BUF_SIZE + 64);
  struct Case {
    const char* what;
    std::function<int()> op;
    int expect;
  };
  std::vector<Case> cases = {
      {"DMA length 0", [&] { return dma(e, true, buf.data(), 0, 0); }, -EINVAL},
      {"DMA length 4097", [&] { return dma(e, true, buf.data(), EDU_DMA_BUF_SIZE + 1, 0); }, -EINVAL},
      {"DMA offset+len past buffer", [&] { return dma(e, false, buf.data(), 100, 4000); }, -EINVAL},
      {"DMA offset = 4096", [&] { return dma(e, true, buf.data(), 1, EDU_DMA_BUF_SIZE); }, -EINVAL},
      {"DMA offset near UINT32_MAX (overflow)", [&] { return dma(e, true, buf.data(), 16, 0xfffffff8u); }, -EINVAL},
      {"DMA NULL user buffer", [&] { return dma(e, true, nullptr, 64, 0); }, -EFAULT},
      {"DMA unmapped user buffer", [&] { return dma(e, false, reinterpret_cast<void*>(0x10), 64, 0); }, -EFAULT},
      {"DMA kernel address", [&] { return dma(e, true, reinterpret_cast<void*>(0xffff888000000000ull), 64, 0); }, -EFAULT},
      {"ioctl with NULL argument", [&] { return e.ioc(EDU_IOC_INFO, static_cast<edu_info*>(nullptr)); }, -EFAULT},
      {"unknown ioctl number", [&] { int x = 0; return e.ioc(_IOR(EDU_IOC_MAGIC, 99, int), &x); }, -ENOTTY},
      {"foreign ioctl magic", [&] { int x = 0; return e.ioc(_IOR('Z', 0, int), &x); }, -ENOTTY},
      {"factorial n > max", [&] { edu_factorial f{EDU_FACT_MAX + 1, 0, 0}; return e.ioc(EDU_IOC_FACTORIAL, &f); }, -EINVAL},
      {"raise IRQ value 0", [&] { edu_irq q{0, 0, 0}; return e.ioc(EDU_IOC_RAISE_IRQ, &q); }, -EINVAL},
  };
  for (auto& cs : cases) {
    int r = cs.op();
    CHECK(r == cs.expect, "%s: expected %s, got %s", cs.what, std::strerror(-cs.expect),
          r ? std::strerror(-r) : "success");
  }
  // The device must still be fully functional after the abuse
  edu_liveness l{0x12345678, 0};
  CHECK(e.ioc(EDU_IOC_LIVENESS, &l) == 0 && l.out == ~0x12345678u, "device unhealthy after error tests");
  return fmt("%zu invalid requests rejected with the right errno; device healthy afterwards", cases.size());
}

std::string t_concurrency(Edu& e, Ctx& c) {
  const int threads = 4, per = c.quick ? 10 : 40;
  std::atomic<int> errors{0}, ops{0};
  std::string first;
  std::mutex mu;
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t) {
    ts.emplace_back([&, t] {
      std::mt19937 rng(c.rng() + t);
      auto fail = [&](const std::string& m) {
        if (errors++ == 0) {
          std::lock_guard<std::mutex> g(mu);
          first = m;
        }
      };
      for (int k = 0; k < per; ++k) {
        switch ((k + t) % 3) {
          case 0: {
            edu_liveness l{static_cast<uint32_t>(rng()), 0};
            if (e.ioc(EDU_IOC_LIVENESS, &l) || l.out != ~l.in) fail("liveness");
            break;
          }
          case 1: {
            uint32_t n = rng() % 30;
            edu_factorial f{n, 0, 0};
            if (e.ioc(EDU_IOC_FACTORIAL, &f) || f.result != fact_mod32(n)) fail(fmt("factorial(%u)", n));
            break;
          }
          default: {
            // Each thread owns a disjoint 1 KiB slice; a lost or interleaved
            // operation shows up as another thread's bytes
            if (k % 4) {
              edu_liveness l{static_cast<uint32_t>(rng()), 0};
              if (e.ioc(EDU_IOC_LIVENESS, &l) || l.out != ~l.in) fail("liveness");
              break;
            }
            std::vector<uint8_t> w(1024), r(1024);
            for (auto& b : w) b = static_cast<uint8_t>(rng());
            if (dma(e, true, w.data(), 1024, 1024 * t) || dma(e, false, r.data(), 1024, 1024 * t) || w != r)
              fail(fmt("dma slice %d", t));
          }
        }
        ops++;
      }
    });
  }
  for (auto& t : ts) t.join();
  CHECK(errors == 0, "%d of %d operations failed (first: %s)", errors.load(), ops.load(), first.c_str());
  edu_info i = e.info();
  CHECK(i.timeouts == 0 && i.spurious_irqs == 0, "timeouts=%llu spurious=%llu",
        static_cast<unsigned long long>(i.timeouts), static_cast<unsigned long long>(i.spurious_irqs));
  return fmt("%d threads x %d mixed operations on one device, all correct; 0 timeouts, 0 spurious IRQs",
             threads, per);
}

// ----------------------------------------------------------------------------- hot-unplug
sigjmp_buf g_jmp;
volatile sig_atomic_t g_sig = 0;
void on_fault(int s) {
  g_sig = s;
  siglongjmp(g_jmp, 1);
}

bool wait_for(const std::function<bool()>& pred, int ms) {
  for (int k = 0; k < ms / 20; ++k) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return pred();
}

int hotplug(const std::string& dev) {
  run("hotplug_surprise_removal", fs::path(dev).filename(), [&] {
    auto e = std::make_unique<Edu>(dev);
    fs::path pci = e->pci_dir();
    std::string bdf = pci.filename();
    void* p = ::mmap(nullptr, 4096, PROT_READ, MAP_SHARED, e->fd(), 0);
    CHECK(p != MAP_FAILED, "mmap: %s", std::strerror(errno));
    auto* regs = static_cast<volatile uint32_t*>(p);
    CHECK((regs[0] & 0xff) == 0xed, "BAR not readable before removal");

    // Remove the function from under the open file and the live mapping
    std::ofstream(pci / "remove") << "1";
    CHECK(wait_for([&] { return !fs::exists(pci); }, 3000), "%s still present after remove", bdf.c_str());

    edu_info i{};
    int r = e->ioc(EDU_IOC_INFO, &i);
    CHECK(r == -ENODEV, "ioctl on a removed device returned %s, expected ENODEV",
          r ? std::strerror(-r) : "success");

    struct sigaction sa {}, old_bus{}, old_segv{};
    sa.sa_handler = on_fault;
    sigaction(SIGBUS, &sa, &old_bus);
    sigaction(SIGSEGV, &sa, &old_segv);
    volatile bool faulted = false;   // must survive siglongjmp
    if (sigsetjmp(g_jmp, 1) == 0) {
      volatile uint32_t v = regs[0];
      (void)v;
    } else {
      faulted = true;
    }
    sigaction(SIGBUS, &old_bus, nullptr);
    sigaction(SIGSEGV, &old_segv, nullptr);
    ::munmap(p, 4096);
    CHECK(faulted, "stale BAR mapping still readable after removal (not revoked)");
    int sig = g_sig;
    e.reset();  // last close frees the driver's device structure

    // Bring it back and check the re-probed device works
    std::ofstream("/sys/bus/pci/rescan") << "1";
    CHECK(wait_for([&] { return fs::exists(fs::path("/sys/bus/pci/devices") / bdf / "driver"); }, 5000),
          "%s not re-probed after rescan", bdf.c_str());
    std::string again;
    CHECK(wait_for([&] {
            for (auto& m : fs::directory_iterator("/sys/class/misc")) {
              std::string n = m.path().filename();
              if (n.rfind("edu", 0) == 0 &&
                  fs::canonical(m.path() / "device").filename() == bdf && fs::exists("/dev/" + n)) {
                again = "/dev/" + n;
                return true;
              }
            }
            return false;
          }, 5000),
          "no /dev node for %s after rescan", bdf.c_str());
    // The driver must return the index on remove, so the re-probed function
    // gets its old name back (no unbounded edu2, edu3, ... after replugs)
    CHECK(again == dev, "re-probed device is %s, expected the freed name %s (index leaked)",
          again.c_str(), dev.c_str());
    Edu e2(again);
    edu_liveness l{0xdeadbeef, 0};
    CHECK(e2.ioc(EDU_IOC_LIVENESS, &l) == 0 && l.out == ~0xdeadbeefu, "re-probed device not functional");
    return fmt("%s removed with fd + mmap open: ioctl -> ENODEV, stale mapping -> %s; rescan re-probed it as %s",
               bdf.c_str(), sig == SIGBUS ? "SIGBUS" : "SIGSEGV", again.c_str());
  });
  return g_fail ? 1 : 0;
}

std::vector<std::string> all_devices() {
  std::vector<std::string> v;
  for (auto& p : fs::directory_iterator("/dev"))
    if (p.path().filename().string().rfind("edu", 0) == 0) v.push_back(p.path());
  std::sort(v.begin(), v.end());
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> devs;
  bool quick = false, hot = false;
  unsigned seed = static_cast<unsigned>(Clock::now().time_since_epoch().count());
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--dev" && i + 1 < argc) devs.push_back(argv[++i]);
    else if (a == "--all") devs = all_devices();
    else if (a == "--quick") quick = true;
    else if (a == "--hotplug") hot = true;
    else if (a == "--seed" && i + 1 < argc) seed = std::stoul(argv[++i]);
    else {
      std::fprintf(stderr, "usage: %s [--all | --dev /dev/eduN] [--quick] [--seed N] [--hotplug]\n", argv[0]);
      return 2;
    }
  }
  if (devs.empty()) devs = all_devices();
  std::printf("EDU-INFO {\"seed\":%u,\"devices\":%zu,\"quick\":%s}\n", seed, devs.size(), quick ? "true" : "false");
  if (devs.empty()) {
    report("enumeration", "-", false, 0, "no /dev/edu* devices");
    return 1;
  }
  if (hot) return hotplug(devs.front());

  Ctx c{std::mt19937(seed), quick, 0};
  for (const auto& d : devs) {
    std::unique_ptr<Edu> e;
    std::string name = fs::path(d).filename();
    try {
      e = std::make_unique<Edu>(d);
    } catch (const std::exception& ex) {
      report("open", name, false, 0, ex.what());
      continue;
    }
    run("pci_config", name, [&] { return t_pci_config(*e); });
    run("identity", name, [&] { return t_identity(*e); });
    run("liveness", name, [&] { return t_liveness(*e, c); });
    run("mmio_mmap", name, [&] { return t_mmio_mmap(*e, c); });
    run("factorial_irq", name, [&] { return t_factorial(*e, c); });
    run("interrupts", name, [&] { return t_interrupts(*e, c); });
    run("dma", name, [&] { return t_dma(*e, c); });
    run("error_paths", name, [&] { return t_error_paths(*e); });
    run("concurrency", name, [&] { return t_concurrency(*e, c); });
  }
  std::printf("EDU-SUMMARY {\"pass\":%d,\"fail\":%d}\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
