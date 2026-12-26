// BoxCraft for HarmonyOS — NAPI bridge between ArkTS and the embedded QEMU emulator.
//
// Loads the cross-built QEMU shared libraries (libqemu-system-aarch64-tci.so,
// libqemu-img.so, libslirp.so.0) with dlopen()/dlsym() from the directory this library
// itself was loaded from, validates the VM spec through the vendored upstream
// boxcraft-model crate (Rust staticlib C ABI), runs qemu_system_entry() on a worker
// thread, and exposes the guest serial console (QEMU chardev unix socket) and the QMP
// monitor to ArkTS. A single VM per app process: QEMU global state is not re-entrant.

#include "napi/native_api.h"
#include <hilog/log.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x3300
#define LOG_TAG "BoxCraftQemu"

// C ABI of the Rust bridge crate (rust/boxcraft, vendored upstream boxcraft-model).
extern "C" {
char *box_version(void);
char *box_choices(void);
char *box_evaluate(const char *body);
char *box_snapshot(const char *body);
char *box_library(const char *body);
void box_free_string(char *s);
}

namespace {

typedef int (*QemuSystemEntry)(int, const char **);
typedef int (*QemuImgEntry)(int, const char **);

constexpr int kStateNever = 0;
constexpr int kStateRunning = 1;
constexpr int kStateExited = 2;

struct Libs {
    void *slirp = nullptr;
    void *qemu = nullptr;
    void *img = nullptr;
    QemuSystemEntry system_entry = nullptr;
    QemuImgEntry img_entry = nullptr;
    std::string dir;
    std::string qemu_lib;
    std::string slirp_err;
    std::string qemu_err;
    std::string img_err;
    bool slirp_tried = false;
    bool qemu_tried = false;
    bool img_tried = false;
};

std::mutex g_mu;
Libs g_libs;
bool g_dir_resolved = false;

std::string g_files_dir;
std::string g_serial_path;
std::string g_qmp_path;
std::atomic<int> g_vm_state{kStateNever};
std::atomic<int> g_exit_code{-999};
std::atomic<long long> g_serial_total{0};
std::atomic<bool> g_serial_connected{false};
std::atomic<bool> g_stop_reader{false};
int g_serial_fd = -1;
std::mutex g_serial_mu;
std::string g_serial_pending;

// ----------------------------------------------------------------------------
// JSON helpers
// ----------------------------------------------------------------------------

std::string JsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

struct JVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;

    bool IsNum() const { return type == Num; }
    bool IsStr() const { return type == Str; }
    bool IsArr() const { return type == Arr; }
    bool IsObj() const { return type == Obj; }
    bool IsBool() const { return type == Bool; }
    double NumOr(double d) const { return type == Num ? num : d; }
    bool BoolOr(bool d) const { return type == Bool ? b : d; }
    std::string StrOr(const std::string &d) const { return type == Str ? str : d; }
    const JVal *Get(const std::string &k) const {
        if (type != Obj) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &src) : s_(src) {}

    bool Parse(JVal &out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ >= s_.size();
    }

private:
    const std::string &s_;
    size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t') pos_++;
            else break;
        }
    }

    bool ParseString(std::string &out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        pos_++;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'u': {
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned cp = 0;
                        for (int i = 0; i < 4; i++) {
                            char h = s_[pos_ + i];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                            else return false;
                        }
                        pos_ += 4;
                        if (cp < 0x80) {
                            out += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out += c;
            }
        }
        return false;
    }

    bool ParseValue(JVal &out, int depth) {
        if (depth > 32) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '"') {
            out.type = JVal::Str;
            return ParseString(out.str);
        }
        if (c == '{') {
            out.type = JVal::Obj;
            pos_++;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') { pos_++; return true; }
            while (true) {
                SkipWs();
                std::string key;
                if (!ParseString(key)) return false;
                SkipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                pos_++;
                JVal v;
                if (!ParseValue(v, depth + 1)) return false;
                out.obj[key] = std::move(v);
                SkipWs();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == ',') { pos_++; continue; }
                if (s_[pos_] == '}') { pos_++; return true; }
                return false;
            }
        }
        if (c == '[') {
            out.type = JVal::Arr;
            pos_++;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') { pos_++; return true; }
            while (true) {
                JVal v;
                if (!ParseValue(v, depth + 1)) return false;
                out.arr.push_back(std::move(v));
                SkipWs();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == ',') { pos_++; continue; }
                if (s_[pos_] == ']') { pos_++; return true; }
                return false;
            }
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) { out.type = JVal::Bool; out.b = true; pos_ += 4; return true; }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) { out.type = JVal::Bool; out.b = false; pos_ += 5; return true; }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) { out.type = JVal::Null; pos_ += 4; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char *start = s_.c_str() + pos_;
            char *end = nullptr;
            double v = strtod(start, &end);
            if (end == start) return false;
            pos_ += static_cast<size_t>(end - start);
            out.type = JVal::Num;
            out.num = v;
            return true;
        }
        return false;
    }
};

std::string TakeBoxResult(char *raw) {
    std::string s = raw ? raw : "";
    if (raw) box_free_string(raw);
    return s;
}

std::string MakeError(const std::string &stage, const std::string &msg) {
    return "{\"ok\":false,\"stage\":\"" + JsonEscape(stage) + "\",\"error\":\"" + JsonEscape(msg) + "\"}";
}

// ----------------------------------------------------------------------------
// Library loading (dlopen from the directory of this .so)
// ----------------------------------------------------------------------------

std::string SelfDir() {
    Dl_info info;
    if (dladdr(reinterpret_cast<void *>(&SelfDir), &info) != 0 && info.dli_fname != nullptr) {
        std::string p(info.dli_fname);
        size_t pos = p.find_last_of('/');
        if (pos != std::string::npos) {
            return p.substr(0, pos);
        }
    }
    return ".";
}

void ResolveDirLocked() {
    if (!g_dir_resolved) {
        g_libs.dir = SelfDir();
        g_dir_resolved = true;
        OH_LOG_INFO(LOG_APP, "BoxCraftQemu lib dir: %{public}s", g_libs.dir.c_str());
    }
}

void EnsureSlirpLocked() {
    if (g_libs.slirp_tried) return;
    g_libs.slirp_tried = true;
    std::string full = g_libs.dir + "/libslirp.so.0";
    g_libs.slirp = dlopen(full.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (g_libs.slirp == nullptr) {
        const char *e1 = dlerror();
        g_libs.slirp_err = e1 ? e1 : "dlopen libslirp.so.0 failed";
        g_libs.slirp = dlopen("libslirp.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (g_libs.slirp != nullptr) g_libs.slirp_err.clear();
    }
    if (g_libs.slirp != nullptr) {
        OH_LOG_INFO(LOG_APP, "libslirp.so.0 loaded from %{public}s", full.c_str());
    } else {
        OH_LOG_ERROR(LOG_APP, "libslirp.so.0 load failed: %{public}s", g_libs.slirp_err.c_str());
    }
}

void EnsureQemuLocked() {
    if (g_libs.qemu_tried) return;
    g_libs.qemu_tried = true;
    ResolveDirLocked();
    EnsureSlirpLocked();
    const char *candidates[] = {"libqemu-system-aarch64-tci.so", "libqemu-system-aarch64.so"};
    for (const char *name : candidates) {
        std::string full = g_libs.dir + "/" + name;
        g_libs.qemu = dlopen(full.c_str(), RTLD_LAZY | RTLD_GLOBAL);
        if (g_libs.qemu != nullptr) {
            g_libs.qemu_lib = name;
            break;
        }
        const char *e = dlerror();
        g_libs.qemu_err = std::string(e ? e : "dlopen failed") + " (tried " + full + ")";
        OH_LOG_ERROR(LOG_APP, "dlopen %{public}s failed: %{public}s", full.c_str(), e ? e : "?");
    }
    if (g_libs.qemu != nullptr) {
        g_libs.system_entry = reinterpret_cast<QemuSystemEntry>(dlsym(g_libs.qemu, "qemu_system_entry"));
        if (g_libs.system_entry == nullptr) {
            const char *e = dlerror();
            g_libs.qemu_err = std::string("dlsym(qemu_system_entry): ") + (e ? e : "not found");
            OH_LOG_ERROR(LOG_APP, "%{public}s", g_libs.qemu_err.c_str());
            dlclose(g_libs.qemu);
            g_libs.qemu = nullptr;
            g_libs.qemu_lib.clear();
        } else {
            g_libs.qemu_err.clear();
            OH_LOG_INFO(LOG_APP, "QEMU loaded: %{public}s, qemu_system_entry=%{public}p", g_libs.qemu_lib.c_str(),
                        reinterpret_cast<void *>(g_libs.system_entry));
        }
    }
}

void EnsureImgLocked() {
    if (g_libs.img_tried) return;
    g_libs.img_tried = true;
    ResolveDirLocked();
    std::string full = g_libs.dir + "/libqemu-img.so";
    g_libs.img = dlopen(full.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (g_libs.img == nullptr) {
        const char *e = dlerror();
        g_libs.img_err = e ? e : "dlopen libqemu-img.so failed";
        OH_LOG_ERROR(LOG_APP, "libqemu-img.so load failed: %{public}s", g_libs.img_err.c_str());
        return;
    }
    g_libs.img_entry = reinterpret_cast<QemuImgEntry>(dlsym(g_libs.img, "qemu_img_entry"));
    if (g_libs.img_entry == nullptr) {
        const char *e = dlerror();
        g_libs.img_err = std::string("dlsym(qemu_img_entry): ") + (e ? e : "not found");
        OH_LOG_ERROR(LOG_APP, "%{public}s", g_libs.img_err.c_str());
        dlclose(g_libs.img);
        g_libs.img = nullptr;
    } else {
        g_libs.img_err.clear();
        OH_LOG_INFO(LOG_APP, "libqemu-img.so loaded, qemu_img_entry=%{public}p",
                    reinterpret_cast<void *>(g_libs.img_entry));
    }
}

std::string LoaderJsonLocked() {
    return "{\"dir\":\"" + JsonEscape(g_libs.dir) + "\"" +
           ",\"slirp_loaded\":" + (g_libs.slirp ? "true" : "false") +
           ",\"slirp_error\":\"" + JsonEscape(g_libs.slirp_err) + "\"" +
           ",\"qemu_loaded\":" + (g_libs.qemu ? "true" : "false") +
           ",\"qemu_lib\":\"" + JsonEscape(g_libs.qemu_lib) + "\"" +
           ",\"qemu_error\":\"" + JsonEscape(g_libs.qemu_err) + "\"" +
           ",\"system_entry\":" + (g_libs.system_entry ? "true" : "false") +
           ",\"img_loaded\":" + (g_libs.img ? "true" : "false") +
           ",\"img_error\":\"" + JsonEscape(g_libs.img_err) + "\"" +
           ",\"img_entry\":" + (g_libs.img_entry ? "true" : "false") + "}";
}

// ----------------------------------------------------------------------------
// Terminal sanitizer: drops ANSI/VT escape sequences and control bytes, keeps
// UTF-8 text and newlines so the guest console renders as plain text in ArkUI.
// ----------------------------------------------------------------------------

struct TermState {
    int state = 0;  // 0 normal, 1 after ESC, 2 CSI, 3 OSC, 4 skip-one, 5 OSC after ESC
    bool last_cr = false;
    int utf8_need = 0;
    unsigned int cp = 0;
    unsigned int min_cp = 0;
};

void EmitUtf8(std::string &out, unsigned int cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

void SanitizeAppend(TermState &ts, const char *data, size_t len, std::string &out) {
    for (size_t i = 0; i < len; i++) {
        unsigned char b = static_cast<unsigned char>(data[i]);
        // UTF-8 continuation handling (also accepted inside escape sequences? no: handled first)
        if (ts.utf8_need > 0) {
            if ((b & 0xC0) == 0x80) {
                ts.cp = (ts.cp << 6) | (b & 0x3F);
                ts.utf8_need--;
                if (ts.utf8_need == 0) {
                    if (ts.cp >= ts.min_cp && ts.cp <= 0x10FFFF && !(ts.cp >= 0xD800 && ts.cp <= 0xDFFF)) {
                        if (ts.last_cr) { out += '\n'; ts.last_cr = false; }
                        EmitUtf8(out, ts.cp);
                    } else {
                        out += '?';
                    }
                }
            } else {
                ts.utf8_need = 0;
                out += '?';
                // fall through to process b in normal state
            }
            if (ts.utf8_need > 0 || (b & 0xC0) == 0x80) continue;
        }
        if (ts.state != 0) {
            switch (ts.state) {
                case 1:  // after ESC
                    if (b == '[') ts.state = 2;
                    else if (b == ']') ts.state = 3;
                    else if (b == '(' || b == ')' || b == '#' || b == '%') ts.state = 4;
                    else ts.state = 0;
                    break;
                case 2:  // CSI: parameter/intermediate bytes 0x20-0x3f, final 0x40-0x7e
                    if (b >= 0x40 && b <= 0x7E) ts.state = 0;
                    break;
                case 3:  // OSC: until BEL or ESC
                    if (b == 0x07) ts.state = 0;
                    else if (b == 0x1B) ts.state = 5;
                    break;
                case 4:  // skip one byte
                    ts.state = 0;
                    break;
                case 5:  // OSC after ESC: '\' terminates, otherwise back to OSC
                    if (b == '\\') ts.state = 0;
                    else ts.state = 3;
                    break;
                default:
                    ts.state = 0;
                    break;
            }
            continue;
        }
        if (b == 0x1B) {
            ts.state = 1;
            continue;
        }
        if (b == '\r') {
            ts.last_cr = true;
            continue;
        }
        if (b == '\n') {
            out += '\n';
            ts.last_cr = false;
            continue;
        }
        if (b == '\t') {
            if (ts.last_cr) { out += '\n'; ts.last_cr = false; }
            out += '\t';
            continue;
        }
        if (b < 0x20 || b == 0x7F) {
            continue;  // drop other control bytes
        }
        if (b < 0x80) {
            if (ts.last_cr) { out += '\n'; ts.last_cr = false; }
            out += static_cast<char>(b);
            continue;
        }
        // start of a UTF-8 multibyte sequence
        if ((b & 0xE0) == 0xC0) { ts.utf8_need = 1; ts.cp = b & 0x1F; ts.min_cp = 0x80; }
        else if ((b & 0xF0) == 0xE0) { ts.utf8_need = 2; ts.cp = b & 0x0F; ts.min_cp = 0x800; }
        else if ((b & 0xF8) == 0xF0) { ts.utf8_need = 3; ts.cp = b & 0x07; ts.min_cp = 0x10000; }
        else { out += '?'; }
        if (ts.utf8_need > 0 && ts.last_cr) { out += '\n'; ts.last_cr = false; }
    }
}

// ----------------------------------------------------------------------------
// Serial console over the QEMU chardev unix socket (-serial unix:<path>,server,nowait)
// ----------------------------------------------------------------------------

int ConnectUnix(const std::string &path, int timeout_ms, int retry_ms) {
    int waited = 0;
    while (true) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof(addr.sun_path)) {
            close(fd);
            return -1;
        }
        strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
            return fd;
        }
        close(fd);
        if (g_stop_reader.load() || g_vm_state.load() == kStateExited) return -1;
        if (waited >= timeout_ms) return -1;
        struct timespec ts;
        ts.tv_sec = retry_ms / 1000;
        ts.tv_nsec = static_cast<long>(retry_ms % 1000) * 1000000L;
        nanosleep(&ts, nullptr);
        waited += retry_ms;
    }
}

void SerialReaderLoop() {
    int fd = ConnectUnix(g_serial_path, 120000, 50);
    if (fd < 0) {
        OH_LOG_WARN(LOG_APP, "serial socket connect failed/aborted: %{public}s", g_serial_path.c_str());
        g_serial_connected.store(false);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_serial_mu);
        g_serial_fd = fd;
    }
    g_serial_connected.store(true);
    OH_LOG_INFO(LOG_APP, "serial socket connected: %s", g_serial_path.c_str());
    TermState ts;
    char buf[4096];
    bool draining = false;
    while (!g_stop_reader.load()) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr > 0) {
            if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    std::string clean;
                    clean.reserve(static_cast<size_t>(n) + 8);
                    SanitizeAppend(ts, buf, static_cast<size_t>(n), clean);
                    g_serial_total.fetch_add(n);
                    std::lock_guard<std::mutex> lk(g_serial_mu);
                    g_serial_pending += clean;
                    if (g_serial_pending.size() > 512 * 1024) {
                        g_serial_pending.erase(0, g_serial_pending.size() - 512 * 1024);
                    }
                } else if (n == 0) {
                    break;  // EOF: QEMU closed the chardev (VM exit)
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    break;
                }
            }
        }
        if (g_vm_state.load() == kStateExited) {
            if (draining) break;
            draining = true;
            // one last non-blocking drain pass; loop again to read whatever is buffered
            continue;
        } else {
            draining = false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_serial_mu);
        if (g_serial_fd == fd) g_serial_fd = -1;
    }
    g_serial_connected.store(false);
    close(fd);
    OH_LOG_INFO(LOG_APP, "serial socket closed");
}

// ----------------------------------------------------------------------------
// QMP monitor (unix socket)
// ----------------------------------------------------------------------------

bool ReadLineTimeout(int fd, std::string &line, int timeout_ms) {
    line.clear();
    int waited = 0;
    char c;
    while (waited < timeout_ms) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 50);
        waited += 50;
        if (pr <= 0) {
            if (g_vm_state.load() == kStateExited) return false;
            continue;
        }
        ssize_t n = recv(fd, &c, 1, MSG_DONTWAIT);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            return false;
        }
        if (c == '\n') return true;
        if (c != '\r') {
            if (line.size() < 65536) line += c;
        }
    }
    return false;
}

std::string QmpExecute(const std::string &cmd_key) {
    std::string execute;
    std::string trimmed = cmd_key;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    if (trimmed.empty()) return MakeError("qmp", "empty monitor command");
    if (trimmed[0] == '{') {
        // raw QMP JSON object: extract "execute" for reporting, send as-is
        JVal v;
        JsonParser p(trimmed);
        if (!p.Parse(v) || !v.IsObj() || v.Get("execute") == nullptr) {
            return MakeError("qmp", "raw QMP command must be a JSON object with an 'execute' field");
        }
        execute = v.Get("execute")->StrOr("");
    } else if (trimmed == "powerdown" || trimmed == "system_powerdown") {
        execute = "system_powerdown";
    } else if (trimmed == "quit") {
        execute = "quit";
    } else if (trimmed == "status") {
        execute = "query-status";
    } else if (trimmed == "cpus") {
        execute = "query-cpus-fast";
    } else if (trimmed == "memory") {
        execute = "query-memory-size-summary";
    } else if (trimmed == "version") {
        execute = "query-version";
    } else if (trimmed == "commands") {
        execute = "query-commands";
    } else {
        execute = trimmed;
    }
    std::string payload = trimmed[0] == '{' ? trimmed : ("{\"execute\":\"" + execute + "\"}");

    int fd = ConnectUnix(g_qmp_path, 2500, 40);
    if (fd < 0) return MakeError("qmp", "cannot connect to QMP socket " + g_qmp_path + " (VM not running?)");
    std::string line;
    if (!ReadLineTimeout(fd, line, 2500)) {
        close(fd);
        return MakeError("qmp", "no QMP greeting");
    }
    std::string cap = "{\"execute\":\"qmp_capabilities\"}\n";
    if (send(fd, cap.data(), cap.size(), MSG_NOSIGNAL) <= 0) {
        close(fd);
        return MakeError("qmp", "failed to send qmp_capabilities");
    }
    if (!ReadLineTimeout(fd, line, 2500)) {
        close(fd);
        return MakeError("qmp", "no qmp_capabilities response");
    }
    std::string req = payload + "\n";
    if (send(fd, req.data(), req.size(), MSG_NOSIGNAL) <= 0) {
        close(fd);
        return MakeError("qmp", "failed to send QMP command");
    }
    std::string resp;
    if (!ReadLineTimeout(fd, resp, 3000)) {
        // some commands (quit) close the socket without replying
        close(fd);
        return "{\"ok\":true,\"execute\":\"" + JsonEscape(execute) + "\",\"response\":\"\"}";
    }
    close(fd);
    return "{\"ok\":true,\"execute\":\"" + JsonEscape(execute) + "\",\"response\":\"" + JsonEscape(resp) + "\"}";
}

// ----------------------------------------------------------------------------
// Disk creation through libqemu-img.so (qemu_img_entry) in a forked child,
// matching HiSH's proven fork + pipe pattern (qemu-img's main() is one-shot,
// installs state and may exit() on errors, so the app process must not run it).
// ----------------------------------------------------------------------------

std::string CreateDiskLocked(const std::string &path, long size_mb) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        return "{\"ok\":true,\"existing\":true,\"path\":\"" + JsonEscape(path) + "\",\"size_bytes\":" +
               std::to_string(static_cast<long long>(st.st_size)) + ",\"format\":\"qcow2\"}";
    }
    EnsureImgLocked();
    if (g_libs.img_entry == nullptr) {
        return MakeError("qemu-img", "libqemu-img.so not available: " + g_libs.img_err);
    }
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return MakeError("qemu-img", std::string("pipe failed: ") + strerror(errno));
    }
    std::string size_str = std::to_string(size_mb) + "M";
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return MakeError("qemu-img", std::string("fork failed: ") + strerror(errno));
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        signal(SIGPIPE, SIG_DFL);
        setbuf(stdout, nullptr);
        setbuf(stderr, nullptr);
        std::string a0 = "qemu-img";
        std::string a1 = "create";
        std::string a2 = "-f";
        std::string a3 = "qcow2";
        std::string a4 = path;
        std::string a5 = size_str;
        const char *argv[] = {a0.c_str(), a1.c_str(), a2.c_str(), a3.c_str(), a4.c_str(), a5.c_str(), nullptr};
        int rc = g_libs.img_entry(6, argv);
        _exit(rc & 0xFF);
    }
    close(pipefd[1]);
    std::string output;
    char buf[1024];
    while (true) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            if (output.size() < 8192) output.append(buf, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int exit_code = -1;
    bool exited_ok = false;
    bool signalled = false;
    int term_sig = 0;
    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);
        exited_ok = exit_code == 0;
    } else if (WIFSIGNALED(status)) {
        signalled = true;
        term_sig = WTERMSIG(status);
    }
    long long fsize = -1;
    if (stat(path.c_str(), &st) == 0) fsize = static_cast<long long>(st.st_size);
    bool ok = (exited_ok || (signalled && term_sig >= 32)) && fsize > 0;
    std::string out = "{\"ok\":";
    out += ok ? "true" : "false";
    out += ",\"exit_code\":" + std::to_string(exit_code);
    out += ",\"signal\":" + std::to_string(signalled ? term_sig : 0);
    out += ",\"path\":\"" + JsonEscape(path) + "\"";
    out += ",\"size_bytes\":" + std::to_string(fsize);
    out += ",\"format\":\"qcow2\"";
    out += ",\"output\":\"" + JsonEscape(output) + "\"";
    if (!ok) out += ",\"error\":\"qemu-img create failed\"";
    out += "}";
    return out;
}

// ----------------------------------------------------------------------------
// BoxCraft model evaluation (upstream boxcraft-model through the Rust bridge)
// ----------------------------------------------------------------------------

struct ModelEval {
    bool ok = false;
    bool valid = false;
    bool firmware_ok = false;
    int cpus = 2;
    int memory_mib = 256;
    int disk_gib = 1;
    std::string error;
    std::string raw_json;
    std::string summary;
};

ModelEval EvaluateModel(const std::string &name, int cpus, int memory_mb, int disk_mb) {
    ModelEval ev;
    int disk_gib = static_cast<int>(std::ceil(static_cast<double>(disk_mb) / 1024.0));
    if (disk_gib < 1) disk_gib = 1;
    std::string body = "{\"config\":{\"name\":\"" + JsonEscape(name) + "\",\"guest\":\"Linux\"";
    body += ",\"cpus\":" + std::to_string(cpus);
    body += ",\"memory_mib\":" + std::to_string(memory_mb);
    body += ",\"disk_gib\":" + std::to_string(disk_gib);
    body += ",\"network\":\"nat\",\"architecture\":\"aarch64\",\"firmware\":\"auto\"}";
    body += ",\"host_allows\":true,\"existing_names\":[],\"seconds\":" + std::to_string(static_cast<long long>(time(nullptr))) + "}";
    ev.raw_json = TakeBoxResult(box_evaluate(body.c_str()));
    JVal v;
    JsonParser p(ev.raw_json);
    if (!p.Parse(v) || !v.IsObj()) {
        ev.error = "cannot parse boxcraft-model response";
        ev.summary = "boxcraft-model response parse failure";
        return ev;
    }
    const JVal *okv = v.Get("ok");
    const JVal *validv = v.Get("valid");
    const JVal *fwv = v.Get("firmware_ok");
    ev.ok = okv && okv->BoolOr(false);
    ev.valid = validv && validv->BoolOr(false);
    ev.firmware_ok = fwv && fwv->BoolOr(false);
    const JVal *errv = v.Get("error");
    if (errv && errv->IsStr()) ev.error = errv->str;
    const JVal *fwerr = v.Get("firmware_error");
    if (ev.error.empty() && fwerr && fwerr->IsStr()) ev.error = fwerr->str;
    const JVal *cfg = v.Get("config");
    if (cfg && cfg->IsObj()) {
        const JVal *c = cfg->Get("cpus");
        const JVal *m = cfg->Get("memory_mib");
        const JVal *d = cfg->Get("disk_gib");
        if (c && c->IsNum()) ev.cpus = static_cast<int>(c->num);
        if (m && m->IsNum()) ev.memory_mib = static_cast<int>(m->num);
        if (d && d->IsNum()) ev.disk_gib = static_cast<int>(d->num);
    }
    const JVal *der = v.Get("derived");
    std::string arch_label, cpu_label, net_label, fw_label, guest_reset;
    if (der && der->IsObj()) {
        if (auto *x = der->Get("architecture_label")) arch_label = x->StrOr("");
        if (auto *x = der->Get("cpu_model_label")) cpu_label = x->StrOr("");
        if (auto *x = der->Get("network_label")) net_label = x->StrOr("");
        if (auto *x = der->Get("firmware_label")) fw_label = x->StrOr("");
        if (auto *x = der->Get("guest_reset_label")) guest_reset = x->StrOr("");
    }
    ev.summary = "boxcraft-model validate=" + std::string(ev.valid ? "ok" : "FAIL") +
                 " firmware=" + std::string(ev.firmware_ok ? "ok" : "FAIL") +
                 " cpus=" + std::to_string(ev.cpus) + " memory_mib=" + std::to_string(ev.memory_mib) +
                 " disk_gib=" + std::to_string(ev.disk_gib) +
                 " arch=" + arch_label + " cpu=" + cpu_label + " net=" + net_label +
                 " firmware=" + fw_label + " reset=" + guest_reset;
    return ev;
}

// ----------------------------------------------------------------------------
// NAPI helpers
// ----------------------------------------------------------------------------

std::string ArgString(napi_env env, napi_value v) {
    size_t len = 0;
    napi_valuetype t;
    if (napi_typeof(env, v, &t) != napi_ok || t != napi_string) return std::string();
    if (napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return std::string();
    std::string s(len + 1, '\0');
    size_t copied = 0;
    napi_get_value_string_utf8(env, v, &s[0], len + 1, &copied);
    s.resize(copied);
    return s;
}

napi_value RetString(napi_env env, const std::string &s) {
    napi_value out = nullptr;
    napi_create_string_utf8(env, s.c_str(), s.size(), &out);
    return out;
}

std::string SerialStatusJsonLocked() {
    return "{\"started\":" + std::string(g_vm_state.load() != kStateNever ? "true" : "false") +
           ",\"running\":" + std::string(g_vm_state.load() == kStateRunning ? "true" : "false") +
           ",\"exit_code\":" + std::to_string(g_exit_code.load()) +
           ",\"serial_bytes\":" + std::to_string(g_serial_total.load()) +
           ",\"serial_connected\":" + std::string(g_serial_connected.load() ? "true" : "false") + "}";
}

// ----------------------------------------------------------------------------
// NAPI functions
// ----------------------------------------------------------------------------

napi_value InitBridge(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string files_dir = argc > 0 ? ArgString(env, args[0]) : std::string();
    if (files_dir.empty()) {
        return RetString(env, MakeError("initBridge", "filesDir is empty"));
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_files_dir = files_dir;
        ResolveDirLocked();
        EnsureSlirpLocked();
        EnsureQemuLocked();
        EnsureImgLocked();
    }
    std::string vm_dir = files_dir + "/vm";
    ::mkdir(vm_dir.c_str(), 0755);
    std::string version = TakeBoxResult(box_version());
    std::lock_guard<std::mutex> lk(g_mu);
    std::string out = "{\"ok\":true,\"files_dir\":\"" + JsonEscape(files_dir) + "\",\"bridge\":";
    out += version.empty() ? "{}" : version;
    out += ",\"loader\":" + LoaderJsonLocked() + "}";
    return RetString(env, out);
}

napi_value Version(napi_env env, napi_callback_info info) {
    (void)info;
    return RetString(env, TakeBoxResult(box_version()));
}

napi_value Choices(napi_env env, napi_callback_info info) {
    (void)info;
    return RetString(env, TakeBoxResult(box_choices()));
}

napi_value BridgeStatus(napi_env env, napi_callback_info info) {
    (void)info;
    std::lock_guard<std::mutex> lk(g_mu);
    std::string out = "{\"ok\":true,\"loader\":" + LoaderJsonLocked() + ",\"vm\":" + SerialStatusJsonLocked() + "}";
    return RetString(env, out);
}

napi_value ValidateVm(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string spec_str = argc > 0 ? ArgString(env, args[0]) : std::string("{}");
    JVal spec;
    JsonParser p(spec_str);
    if (!p.Parse(spec) || !spec.IsObj()) {
        return RetString(env, MakeError("boxcraft-model", "invalid spec JSON"));
    }
    std::string name = "BoxCraft VM";
    if (auto *x = spec.Get("name")) name = x->StrOr(name);
    int cpus = static_cast<int>((spec.Get("cpus") ? spec.Get("cpus")->NumOr(2) : 2));
    int mem = static_cast<int>((spec.Get("memory_mb") ? spec.Get("memory_mb")->NumOr(256) : 256));
    int disk_mb = static_cast<int>((spec.Get("disk_mb") ? spec.Get("disk_mb")->NumOr(64) : 64));
    ModelEval ev = EvaluateModel(name, cpus, mem, disk_mb);
    std::string out = "{\"ok\":true,\"summary\":\"" + JsonEscape(ev.summary) + "\",\"model\":";
    out += ev.raw_json.empty() ? "{}" : ev.raw_json;
    out += "}";
    return RetString(env, out);
}

napi_value CreateDisk(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string spec_str = argc > 0 ? ArgString(env, args[0]) : std::string("{}");
    JVal spec;
    JsonParser p(spec_str);
    if (!p.Parse(spec) || !spec.IsObj()) return RetString(env, MakeError("qemu-img", "invalid disk spec JSON"));
    std::string path = spec.Get("path") ? spec.Get("path")->StrOr("") : "";
    long size_mb = static_cast<long>((spec.Get("size_mb") ? spec.Get("size_mb")->NumOr(64) : 64));
    if (path.empty()) return RetString(env, MakeError("qemu-img", "disk path is empty"));
    if (size_mb < 1) size_mb = 1;
    if (size_mb > 65536) size_mb = 65536;
    std::lock_guard<std::mutex> lk(g_mu);
    return RetString(env, CreateDiskLocked(path, size_mb));
}

napi_value StartVm(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string spec_str = argc > 0 ? ArgString(env, args[0]) : std::string("{}");
    JVal spec;
    JsonParser p(spec_str);
    if (!p.Parse(spec) || !spec.IsObj()) return RetString(env, MakeError("startVm", "invalid spec JSON"));

    int state = g_vm_state.load();
    if (state != kStateNever) {
        std::string msg = "QEMU 在当前应用进程内已经运行过：qemu_system_entry 的全局状态不可重入。";
        if (state == kStateRunning) {
            msg += "虚拟机仍在运行，可在终端输入 poweroff -f 或点击\"关机 (QMP quit)\"。";
        } else {
            msg += "虚拟机已退出，请完全关闭并重新打开应用后再启动新的虚拟机。";
        }
        std::string out = "{\"ok\":false,\"already_started\":true,\"running\":";
        out += state == kStateRunning ? "true" : "false";
        out += ",\"exit_code\":" + std::to_string(g_exit_code.load());
        out += ",\"error\":\"" + JsonEscape(msg) + "\"}";
        return RetString(env, out);
    }

    std::string files_dir;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        files_dir = g_files_dir;
    }
    if (files_dir.empty()) {
        return RetString(env, MakeError("startVm", "initBridge(filesDir) has not been called"));
    }
    std::string kernel = spec.Get("kernel") ? spec.Get("kernel")->StrOr("") : "";
    std::string initrd = spec.Get("initrd") ? spec.Get("initrd")->StrOr("") : "";
    if (kernel.empty() || initrd.empty()) {
        return RetString(env, MakeError("startVm", "kernel/initrd path missing in spec"));
    }
    if (access(kernel.c_str(), R_OK) != 0) {
        return RetString(env, MakeError("startVm", "kernel image not readable: " + kernel));
    }
    if (access(initrd.c_str(), R_OK) != 0) {
        return RetString(env, MakeError("startVm", "initrd not readable: " + initrd));
    }

    // --- Validate and normalize the VM spec through the real upstream boxcraft-model ---
    std::string name = spec.Get("name") ? spec.Get("name")->StrOr("BoxCraft VM") : "BoxCraft VM";
    int in_cpus = static_cast<int>((spec.Get("cpus") ? spec.Get("cpus")->NumOr(2) : 2));
    int in_mem = static_cast<int>((spec.Get("memory_mb") ? spec.Get("memory_mb")->NumOr(256) : 256));
    int in_disk_mb = static_cast<int>((spec.Get("disk_mb") ? spec.Get("disk_mb")->NumOr(64) : 64));
    if (in_cpus < 1) in_cpus = 1;
    if (in_cpus > 4) in_cpus = 4;
    if (in_mem < 128) in_mem = 128;
    if (in_mem > 1024) in_mem = 1024;
    ModelEval ev = EvaluateModel(name, in_cpus, in_mem, in_disk_mb);
    if (!ev.ok || !ev.valid || !ev.firmware_ok) {
        std::string out = "{\"ok\":false,\"stage\":\"boxcraft-model\",\"error\":\"" +
                          JsonEscape(ev.error.empty() ? "boxcraft-model rejected the VM spec" : ev.error) +
                          "\",\"summary\":\"" + JsonEscape(ev.summary) + "\",\"model\":";
        out += ev.raw_json.empty() ? "{}" : ev.raw_json;
        out += "}";
        return RetString(env, out);
    }
    int cpus = ev.cpus;
    int mem_mib = ev.memory_mib;
    if (cpus < 1) cpus = 1;
    if (mem_mib < 64) mem_mib = 64;

    // --- Load the QEMU libraries (dlopen/dlsym from this library's directory) ---
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureQemuLocked();
        if (g_libs.system_entry == nullptr || g_libs.qemu == nullptr) {
            std::string out = "{\"ok\":false,\"stage\":\"dlopen\",\"error\":\"" +
                              JsonEscape(g_libs.qemu_err.empty() ? "cannot load libqemu-system-aarch64-tci.so" : g_libs.qemu_err) +
                              "\",\"loader\":" + LoaderJsonLocked() + "}";
            return RetString(env, out);
        }
    }

    std::string vm_dir = files_dir + "/vm";
    ::mkdir(vm_dir.c_str(), 0755);
    std::string serial_path = vm_dir + "/serial_socket";
    std::string qmp_path = vm_dir + "/qmp_socket";
    ::unlink(serial_path.c_str());
    ::unlink(qmp_path.c_str());

    std::string append = "console=ttyAMA0 rdinit=/init panic=-1 loglevel=4";
    if (auto *x = spec.Get("append")) {
        if (x->IsStr() && !x->str.empty()) append = x->str;
    }
    bool network = spec.Get("network") ? spec.Get("network")->BoolOr(true) : true;
    std::string disk_path = spec.Get("disk_path") ? spec.Get("disk_path")->StrOr("") : "";
    std::string bios_dir = spec.Get("bios_dir") ? spec.Get("bios_dir")->StrOr("") : (files_dir + "/qemu");

    std::vector<std::string> argv;
    argv.push_back("qemu-system-aarch64");
    argv.push_back("-machine");
    argv.push_back("virt,acpi=on,gic-version=max,iommu=none,its=off,usb=off,virtualization=off,"
                   "memory-backend=mem0,compact-highmem=on,dump-guest-core=off,mem-merge=off,hmat=off");
    argv.push_back("-overcommit");
    argv.push_back("cpu-pm=off");
    argv.push_back("-cpu");
    argv.push_back("max,pauth-impdef=on,sve=off,pmu=off");
    argv.push_back("-accel");
    argv.push_back("tcg,tb-size=256");
    argv.push_back("-object");
    argv.push_back("memory-backend-ram,id=mem0,size=" + std::to_string(mem_mib) + "M,merge=off,prealloc=off");
    argv.push_back("-smp");
    argv.push_back("cpus=" + std::to_string(cpus) + ",sockets=1,cores=" + std::to_string(cpus) + ",threads=1");
    argv.push_back("-m");
    argv.push_back(std::to_string(mem_mib) + "M");
    argv.push_back("-rtc");
    argv.push_back("base=utc,clock=host");
    argv.push_back("-display");
    argv.push_back("none");
    argv.push_back("-serial");
    argv.push_back("unix:" + serial_path + ",server,nowait");
    argv.push_back("-qmp");
    argv.push_back("unix:" + qmp_path + ",server,nowait");
    if (access((bios_dir + "/efi-virtio.rom").c_str(), R_OK) == 0) {
        argv.push_back("-L");
        argv.push_back(bios_dir);
    }
    argv.push_back("-kernel");
    argv.push_back(kernel);
    argv.push_back("-initrd");
    argv.push_back(initrd);
    argv.push_back("-append");
    argv.push_back(append);
    argv.push_back("-no-reboot");
    if (network) {
        argv.push_back("-netdev");
        argv.push_back("user,id=net0");
        argv.push_back("-device");
        // romfile= disables the option ROM lookup (no efi-virtio.rom needed for direct kernel boot)
        argv.push_back("virtio-net-pci,netdev=net0,romfile=");
    }
    if (access("/dev/urandom", R_OK) == 0) {
        argv.push_back("-object");
        argv.push_back("rng-random,filename=/dev/urandom,id=rng0");
        argv.push_back("-device");
        argv.push_back("virtio-rng-pci,rng=rng0");
    }
    if (!disk_path.empty() && access(disk_path.c_str(), R_OK) == 0) {
        struct stat dst;
        if (stat(disk_path.c_str(), &dst) == 0 && dst.st_size > 0) {
            argv.push_back("-drive");
            argv.push_back("if=none,id=hd0,format=qcow2,file=" + disk_path);
            argv.push_back("-device");
            argv.push_back("virtio-blk-pci,drive=hd0,romfile=");
        }
    }
    if (auto *x = spec.Get("extra_args")) {
        if (x->IsArr()) {
            for (const JVal &item : x->arr) {
                if (item.IsStr()) argv.push_back(item.str);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_serial_path = serial_path;
        g_qmp_path = qmp_path;
        g_exit_code.store(-999);
        g_serial_total.store(0);
        g_serial_connected.store(false);
        g_stop_reader.store(false);
        {
            std::lock_guard<std::mutex> slk(g_serial_mu);
            g_serial_pending.clear();
        }
        g_vm_state.store(kStateRunning);
    }

    std::string argv_json = "[";
    for (size_t i = 0; i < argv.size(); i++) {
        if (i > 0) argv_json += ",";
        argv_json += "\"" + JsonEscape(argv[i]) + "\"";
    }
    argv_json += "]";
    std::string loader_json;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        loader_json = LoaderJsonLocked();
    }

    QemuSystemEntry entry = g_libs.system_entry;
    auto *heap_argv = new std::vector<std::string>(argv);
    std::thread vm_thread([entry, heap_argv]() {
        std::vector<const char *> cargv;
        cargv.reserve(heap_argv->size() + 1);
        for (const std::string &s : *heap_argv) cargv.push_back(s.c_str());
        cargv.push_back(nullptr);
        OH_LOG_INFO(LOG_APP, "qemu_system_entry starting with %{public}zu args", heap_argv->size());
        int rc = entry(static_cast<int>(cargv.size() - 1), cargv.data());
        OH_LOG_INFO(LOG_APP, "qemu_system_entry returned %{public}d", rc);
        g_exit_code.store(rc);
        g_vm_state.store(kStateExited);
        delete heap_argv;
    });
    vm_thread.detach();
    std::thread reader(SerialReaderLoop);
    reader.detach();

    std::string out = "{\"ok\":true,\"state\":\"running\",\"argv\":" + argv_json +
                      ",\"model\":{\"summary\":\"" + JsonEscape(ev.summary) + "\"}" +
                      ",\"loader\":" + loader_json +
                      ",\"serial_socket\":\"" + JsonEscape(serial_path) + "\"" +
                      ",\"qmp_socket\":\"" + JsonEscape(qmp_path) + "\"}";
    return RetString(env, out);
}

napi_value ReadSerial(napi_env env, napi_callback_info info) {
    (void)info;
    std::string pending;
    {
        std::lock_guard<std::mutex> lk(g_serial_mu);
        pending.swap(g_serial_pending);
    }
    return RetString(env, pending);
}

napi_value WriteSerial(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string text = argc > 0 ? ArgString(env, args[0]) : std::string();
    int fd = -1;
    {
        std::lock_guard<std::mutex> lk(g_serial_mu);
        fd = g_serial_fd;
    }
    if (fd < 0 || !g_serial_connected.load()) {
        return RetString(env, "{\"ok\":false,\"error\":\"serial console not connected yet\"}");
    }
    size_t off = 0;
    int last_errno = 0;
    while (off < text.size()) {
        ssize_t n = send(fd, text.data() + off, text.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        } else {
            last_errno = errno;
            break;
        }
    }
    if (off != text.size()) {
        return RetString(env, "{\"ok\":false,\"written\":" + std::to_string(off) +
                              ",\"error\":\"" + JsonEscape(std::string("serial write failed: ") + strerror(last_errno)) + "\"}");
    }
    return RetString(env, "{\"ok\":true,\"written\":" + std::to_string(off) + "}");
}

napi_value SendMonitor(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string cmd = argc > 0 ? ArgString(env, args[0]) : std::string();
    if (g_vm_state.load() != kStateRunning) {
        return RetString(env, "{\"ok\":false,\"error\":\"VM is not running\",\"vm\":" + SerialStatusJsonLocked() + "}");
    }
    return RetString(env, QmpExecute(cmd));
}

napi_value StopVm(napi_env env, napi_callback_info info) {
    (void)info;
    if (g_vm_state.load() != kStateRunning) {
        return RetString(env, "{\"ok\":false,\"error\":\"VM is not running\",\"vm\":" + SerialStatusJsonLocked() + "}");
    }
    std::string qmp = QmpExecute("quit");
    return RetString(env, "{\"ok\":true,\"qmp\":" + qmp + ",\"vm\":" + SerialStatusJsonLocked() + "}");
}

}  // namespace

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"initBridge", nullptr, InitBridge, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"bridgeStatus", nullptr, BridgeStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"version", nullptr, Version, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"choices", nullptr, Choices, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"validateVm", nullptr, ValidateVm, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"createDisk", nullptr, CreateDisk, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startVm", nullptr, StartVm, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"readSerial", nullptr, ReadSerial, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"writeSerial", nullptr, WriteSerial, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"sendMonitor", nullptr, SendMonitor, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stopVm", nullptr, StopVm, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

static napi_module boxcraftQemuModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "boxcraft_qemu",
    .nm_priv = ((void *)0),
    .reserved = {0},
};

extern "C" __attribute__((constructor)) void RegisterBoxcraftQemuModule(void) {
    napi_module_register(&boxcraftQemuModule);
}
