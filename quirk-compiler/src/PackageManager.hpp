#pragma once
// ---------------------------------------------------------------------------
//  Quirk's built-in package manager — surface area of the `quirk` binary
//  beyond running scripts.
//
//  Subcommands:
//    quirk install [-r <file>] [pkg ...]    install one+ packages (or all from manifest)
//    quirk upgrade [pkg ...]                bump to latest matching versions
//    quirk remove <pkg>                     delete a package
//    quirk list / packages                  list installed packages with versions
//    quirk show <pkg>                       show details for one installed package
//    quirk init [--bin|--lib]               scaffold quirk.toml + src/ + tests/
//    quirk version / --version              print compiler version
//
//  Storage:
//    ./quirk.toml      project manifest (declared deps)
//    ./quirk.lock      lockfile (pinned commits)
//    ./packages/<name>/  cloned repo per dependency
//
//  Resolution backend: plain `git clone`. A package spec is
//    github.com/user/repo[@ref]
//  where `ref` is a tag, branch, or commit SHA. The package's name is
//  the repo basename unless overridden in its manifest.
//
//  This is intentionally bare-bones — no central registry, no semver
//  solver. Designed to be replaceable with a registry-backed resolver
//  later without changing the CLI shape.
// ---------------------------------------------------------------------------

#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <iostream>
#include "Core/ErrorCodes.hpp"    // path is relative to src/ per Makefile -Iinclude
#include "source_ext.hpp"         // .qk / .quirk
#include <filesystem>
#include <cstdlib>
#include <system_error>
#include "platform.hpp"          // unistd / sys/wait / ... (Win32 on Windows)
#include "Watch.hpp"             // quirk watch / run --watch
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h" // quirk_sha256_file (no sha256sum needed)

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern "C" {
#include "third_party/linenoise/linenoise.h"
}

namespace qpm {
// Forward declaration so the half-dozen places inside this header that
// need the running binary's path can call it without depending on order.
// Defined further down where the package-manager helpers live.
static std::string self_binary();
}  // namespace qpm
#include "platform.hpp"
#include <cstdio>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <ctime>
#include <cctype>
#include <functional>
#include <set>
#include <map>
#include <regex>

namespace qpm {

constexpr const char* QUIRK_VERSION = "7.144.1";

namespace fs = std::filesystem;

// ---------------------- Logging ------------------------------------------
//
// One small helper used by every PM command. Three knobs:
//   - color:   ANSI escapes on when stdout is a TTY and $NO_COLOR is unset
//   - verbose: extra detail (URLs, paths, cache locations, timings)
//   - quiet:   only emit `warn`/`err`
//
// Use `log::step("Resolving", "slug 1.0.1")` for cargo-style action lines,
// `log::ok/warn/err` for the trailing per-package marker.
//
namespace log {

inline bool& verbose_flag() { static bool v = false; return v; }
inline bool& quiet_flag()   { static bool q = false; return q; }

inline bool stdout_is_tty() {
    static int cached = -1;
    if (cached < 0) cached = ::isatty(STDOUT_FILENO) ? 1 : 0;
    return cached == 1;
}
inline bool color_enabled() {
    static int cached = -1;
    if (cached < 0) {
        const char* nc = std::getenv("NO_COLOR");
        const char* fc = std::getenv("FORCE_COLOR");
        bool forced = fc && *fc && std::string(fc) != "0";
        if      (forced)        cached = 1;
        else if (nc && *nc)     cached = 0;
        else                    cached = stdout_is_tty() ? 1 : 0;
    }
    return cached == 1;
}

inline const char* RESET()   { return color_enabled() ? "\x1b[0m"  : ""; }
inline const char* BOLD()    { return color_enabled() ? "\x1b[1m"  : ""; }
inline const char* DIM()     { return color_enabled() ? "\x1b[2m"  : ""; }
inline const char* GREEN()   { return color_enabled() ? "\x1b[32m" : ""; }
inline const char* YELLOW()  { return color_enabled() ? "\x1b[33m" : ""; }
inline const char* RED()     { return color_enabled() ? "\x1b[31m" : ""; }
inline const char* CYAN()    { return color_enabled() ? "\x1b[36m" : ""; }
inline const char* BLUE()    { return color_enabled() ? "\x1b[34m" : ""; }

// `step("Resolving", "slug 1.0.1")` →  "    Resolving slug 1.0.1"
// 12-char right-aligned verb pad matches Cargo, so multiple step lines stack
// neatly: the verbs form a tidy left column and the targets line up.
inline void step(const std::string& verb, const std::string& msg) {
    if (quiet_flag()) return;
    int pad = 12 - static_cast<int>(verb.size());
    if (pad < 0) pad = 0;
    std::cout << std::string(pad, ' ')
              << GREEN() << BOLD() << verb << RESET()
              << " " << msg << "\n";
}

inline void ok(const std::string& msg) {
    if (quiet_flag()) return;
    std::cout << "  " << GREEN() << "✓" << RESET() << " " << msg << "\n";
}
inline void warn(const std::string& msg) {
    std::cerr << "  " << YELLOW() << "⚠" << RESET() << " " << msg << "\n";
}
inline void err(const std::string& msg) {
    std::cerr << "  " << RED() << "✗" << RESET() << " " << msg << "\n";
}
inline void note(const std::string& msg) {
    if (quiet_flag()) return;
    std::cout << "  " << DIM() << "·" << RESET() << " " << msg << "\n";
}
inline void download(const std::string& msg) {
    if (quiet_flag()) return;
    std::cout << "  " << CYAN() << "↓" << RESET() << " " << msg << "\n";
}

// Diagnostic detail; only printed when `-v` was passed.
inline void v(const std::string& msg) {
    if (!verbose_flag() || quiet_flag()) return;
    std::cout << "    " << DIM() << msg << RESET() << "\n";
}

inline std::string dim(const std::string& s) {
    return std::string(DIM()) + s + RESET();
}
inline std::string bold(const std::string& s) {
    return std::string(BOLD()) + s + RESET();
}

}  // namespace log

// ---------------------- Downloads ----------------------
// Every file the CLI fetches goes through `net::download`, so they all
// report the same way: a `Downloading <name> (<size>)` step, a pip-style
// progress bar on a TTY, the size / time when done, and a readable
// reason on failure instead of curl's raw exit code. curl does the
// transfer (no libcurl link); the bar is drawn by watching the output
// file grow while curl runs.
namespace net {

inline std::string human_bytes(double b) {
    const char* units[] = {"B", "kB", "MB", "GB"};
    int u = 0;
    while (b >= 1000.0 && u < 3) { b /= 1000.0; u++; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), u == 0 ? "%.0f %s" : "%.1f %s", b, units[u]);
    return buf;
}

inline std::string clock_str(double secs) {
    int t = secs < 0 ? 0 : (int)(secs + 0.5);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    return buf;
}

struct Result {
    bool ok = false;
    int curlRc = 0;        // curl's exit code (network / TLS / timeout)
    long http = 0;         // final HTTP status after redirects
    uintmax_t bytes = 0;
    double secs = 0;
};

// Run curl with `args` (no shell), capturing what it writes to stdout.
// With `bg`, returns at once (0 = started) and leaves the running curl
// in *bg for the caller to read and wait for.
inline int run_curl(const std::vector<std::string>& args, std::string* out, qplat::Child* bg = nullptr) {
    std::vector<std::string> argv = {"curl"};
    argv.insert(argv.end(), args.begin(), args.end());
    qplat::Child c;
    if (!qplat::spawn_capture(argv, c)) return -1;
    if (bg) { *bg = c; return 0; }
    std::string text = qplat::read_all(c);
    if (out) out->append(text);
    return qplat::wait_exit(c);
}

// Content-Length of the final (2xx) response after redirects, or -1
// when the server doesn't say or the URL doesn't resolve to a file.
inline long long remote_size(const std::string& url) {
    if (url.rfind("file://", 0) == 0) {
        std::error_code ec;
        auto size = fs::file_size(url.substr(7), ec);
        return ec ? -1 : (long long)size;
    }
    std::string out;
    if (run_curl({"-sIL", "--max-time", "10", url}, &out) != 0) return -1;
    long long size = -1;
    int status = 0;
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {           // last hop wins
        std::string low;
        for (char c : line) low += (char)std::tolower((unsigned char)c);
        if (low.rfind("http/", 0) == 0) {
            size = -1;
            auto sp = low.find(' ');
            status = sp == std::string::npos ? 0 : std::atoi(low.c_str() + sp + 1);
        } else if (low.rfind("content-length:", 0) == 0) {
            size = std::atoll(low.c_str() + 15);
        }
    }
    return (status >= 200 && status < 300) ? size : -1;
}

inline void draw_bar(uintmax_t got, long long total, double secs) {
    const int width = 32;
    std::string line = "\r\x1b[2K" + std::string(13, ' ');
    double rate = secs > 0.05 ? got / secs : 0;
    if (total > 0) {
        int filled = (int)((double)got / total * width);
        if (filled > width) filled = width;
        // Colour tells done from remaining; without it, use two glyphs.
        const bool c = log::color_enabled();
        line += log::GREEN();
        for (int i = 0; i < filled; i++) line += c ? "━" : "#";
        line += log::RESET();
        line += log::DIM();
        for (int i = filled; i < width; i++) line += c ? "━" : "-";
        line += log::RESET();
        line += " " + human_bytes((double)got) + "/" + human_bytes((double)total);
        if (rate > 0) {
            line += " " + log::dim(human_bytes(rate) + "/s");
            if (got < (uintmax_t)total)
                line += " " + log::dim("eta " + clock_str((total - got) / rate));
        }
    } else {
        line += human_bytes((double)got);
        if (rate > 0) line += " " + log::dim(human_bytes(rate) + "/s");
    }
    std::cerr << line << std::flush;
}

// `a, b, c` wrapped to the terminal width, continuation lines indented to
// column 13 (under a step line's text). Items are (plain text for width,
// text to print).
inline std::string wrap_list(const std::vector<std::pair<std::string, std::string>>& items) {
    int width = qplat::stdout_cols(80);
    if (width <= 40) width = 80;
    std::string out;
    int col = 13;
    for (size_t i = 0; i < items.size(); i++) {
        std::string sep = i + 1 < items.size() ? "," : "";
        int w = 0;                                // display columns (UTF-8 aware)
        for (unsigned char ch : items[i].first + sep) w += (ch & 0xC0) != 0x80;
        if (i > 0 && col + 1 + w > width) { out += "\n" + std::string(13, ' '); col = 13; }
        else if (i > 0) { out += " "; col += 1; }
        out += items[i].second + sep;
        col += w;
    }
    return out;
}

// One file for `download_many`. `label` names it in its step line; an
// empty label downloads silently (probes, small metadata). `size`: the
// expected bytes if known, -1 = ask the server first (HEAD), -2 = don't
// ask (codeload tarballs are generated on the fly and never report one).
struct Item {
    std::string url;
    fs::path out;
    std::string label;
    long long size = -1;
};

// Fetch every item, up to 8 at a time, each in its own curl process. A
// batch of small files then costs about one round trip, not one per file
// (24 stdlib packages: ~10s → ~1s). Separate processes rather than
// `curl --parallel`: curl 7.68 (Ubuntu 20.04) drops a few of GitHub's
// redirected transfers in parallel mode — 0 bytes, status 000, exit 0.
// Display:
//   - one labelled item: its step line, then a live bar (pip-style);
//   - several: each item's step line + full bar prints as it finishes,
//     in the order given, under one live "n/N" line. The live line never
//     spans more than one row, so short terminals can't garble it.
//   - `batchLabel` set: that one step line, then ONE bar for the whole
//     batch (item labels unused) — the stdlib's "argparse (1.0.0), …".
// Off a terminal the bars are replaced by a size (+ time) line.
// `stepLine = false` (single item only) skips the step line, for callers
// that printed their own.
inline std::vector<Result> download_many(std::vector<Item> items, bool stepLine = true,
                                         const std::string& batchLabel = "") {
    std::vector<Result> res(items.size());
    if (items.empty()) return res;
    const bool quiet = log::quiet_flag();
    const bool tty   = ::isatty(STDERR_FILENO);
    const bool batch = !batchLabel.empty() && !quiet;
    std::vector<size_t> shown;                    // labelled items, in order
    for (size_t i = 0; i < items.size(); i++)
        if (!batch && !items[i].label.empty() && !quiet) shown.push_back(i);
    const bool single = shown.size() == 1 && items.size() <= 2;

    long long grand = 0;
    for (size_t i = 0; i < items.size(); i++) {
        Item& it = items[i];
        bool counted = batch || std::find(shown.begin(), shown.end(), i) != shown.end();
        if (!counted) continue;
        if (it.size == -1) it.size = remote_size(it.url);
        if (it.size > 0) grand += it.size;
    }
    if (batch) log::step("Downloading", batchLabel);
    auto step_text = [&](const Item& it) {
        return it.label + (it.size > 0 ? log::dim(" (" + human_bytes((double)it.size) + ")") : "");
    };
    if (single && stepLine) log::step("Downloading", step_text(items[shown[0]]));
    std::cout << std::flush;   // step lines before the bar (stderr)

    std::error_code ec;
    for (auto& it : items) { log::v(it.url); fs::remove(it.out, ec); }
    auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    std::vector<int> done(items.size(), 0);       // 0 running, 1 finished
    size_t nextShown = 0;                         // next item in `shown` to print
    bool live = false;                            // a live line is on screen
    auto size_of = [&](size_t i) -> uintmax_t {
        return fs::exists(items[i].out, ec) ? fs::file_size(items[i].out, ec) : 0;
    };
    auto finish = [&](size_t i, long http, int curlRc) {
        Result& r = res[i];
        r.http  = http;
        r.curlRc = curlRc;
        r.secs  = elapsed();
        r.bytes = size_of(i);
        // file:// has no HTTP status (curl reports 000).
        bool isFile = items[i].url.rfind("file://", 0) == 0;
        r.ok = curlRc == 0 && (isFile || (http >= 200 && http < 300));
        if (!r.ok) fs::remove(items[i].out, ec);
        done[i] = 1;
    };
    // Print finished labelled items, in order, above the live line.
    auto flush_done = [&] {
        while (nextShown < shown.size() && done[shown[nextShown]]) {
            size_t i = shown[nextShown++];
            const Result& r = res[i];
            if (single) {
                if (r.ok && tty) {
                    draw_bar(r.bytes, items[i].size > 0 ? items[i].size : (long long)r.bytes, r.secs);
                    std::cerr << "\n";
                } else if (live) {
                    std::cerr << "\r\x1b[2K" << std::flush;
                } else if (r.ok) {
                    char t[32];
                    std::snprintf(t, sizeof(t), "%.1fs", r.secs);
                    std::cout << std::string(13, ' ')
                              << log::dim(human_bytes((double)r.bytes) + " in "
                                          + (r.secs < 60 ? std::string(t) : clock_str(r.secs))) << "\n";
                }
                live = false;
                continue;
            }
            if (live) { std::cerr << "\r\x1b[2K" << std::flush; live = false; }
            if (!r.ok) continue;                  // the caller reports failures
            log::step("Downloading", step_text(items[i]));
            if (tty) {
                std::cout << std::flush;
                draw_bar(r.bytes, (long long)r.bytes, 0);
                std::cerr << "\n";
            } else {
                std::cout << std::string(13, ' ') << log::dim(human_bytes((double)r.bytes)) << "\n";
            }
        }
    };
    auto batch_got = [&] {
        uintmax_t got = 0;
        for (size_t i = 0; i < items.size(); i++) got += size_of(i);
        return got;
    };
    auto draw_live = [&](double t) {
        if (batch)  { draw_bar(batch_got(), grand, t); live = true; return; }
        if (single) { draw_bar(size_of(shown[0]), items[shown[0]].size, t); live = true; return; }
        size_t n = 0; uintmax_t got = 0;
        for (size_t i : shown) { n += done[i]; got += size_of(i); }
        if (n == shown.size()) return;
        std::string line = "\r\x1b[2K" + std::string(13, ' ')
                         + log::dim(std::to_string(n) + "/" + std::to_string(shown.size()) + " files  ")
                         + human_bytes((double)got) + (grand > 0 ? "/" + human_bytes((double)grand) : "");
        std::cerr << line << std::flush;
        live = true;
    };

    // Up to 8 curls at once; each reports its HTTP status on stdout. A
    // transient failure — a 5xx / 429 (GitHub answers 504 when its file
    // backend is slow), a dropped or timed-out connection — is retried
    // twice, after 0.5s then 1s, before it counts as failed.
    auto transient = [&](size_t i, long http, int rc) {
        if (rc == 7 || rc == 28 || rc == 35 || rc == 52 || rc == 55 || rc == 56) return true;
        if (rc != 0) return false;
        if (http == 0) return items[i].url.rfind("file://", 0) != 0;   // never got a response
        return http == 408 || http == 429 || (http >= 500 && http <= 504);
    };
    struct Proc { qplat::Child child; size_t idx; };
    std::vector<Proc> running;
    std::vector<std::pair<size_t, double>> pending;   // (item, not before this time)
    for (size_t i = 0; i < items.size(); i++) pending.push_back({i, 0});
    std::vector<int> attempts(items.size(), 0);
    double lastDraw = 0;
    while (!pending.empty() || !running.empty()) {
        for (size_t k = 0; k < pending.size() && running.size() < 8;) {
            if (pending[k].second > elapsed()) { k++; continue; }
            size_t i = pending[k].first;
            pending.erase(pending.begin() + k);
            Proc p{qplat::Child{}, i};
            if (run_curl({"-sL", "--connect-timeout", "15", "-o", items[i].out.string(),
                          "-w", "%{http_code}", items[i].url}, nullptr, &p.child) != 0)
                finish(i, 0, -1);
            else
                running.push_back(p);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (size_t k = 0; k < running.size();) {
            int rc = -1;
            if (!qplat::try_wait(running[k].child, &rc)) { k++; continue; }
            std::string code = qplat::read_all(running[k].child);
            size_t i = running[k].idx;
            long http = std::atol(code.c_str());
            running.erase(running.begin() + k);
            if (transient(i, http, rc) && attempts[i] < 2) {
                attempts[i]++;
                log::v("retrying " + items[i].url + " (" + (rc ? "curl " + std::to_string(rc)
                                                                : "HTTP " + std::to_string(http)) + ")");
                fs::remove(items[i].out, ec);
                pending.push_back({i, elapsed() + 0.5 * attempts[i]});
                continue;
            }
            finish(i, http, rc);
        }
        flush_done();
        double t = elapsed();
        if (!tty || (shown.empty() && !batch) || t < 0.2 || t - lastDraw < 0.1) continue;
        draw_live(t);
        lastDraw = t;
    }
    flush_done();
    if (batch) {
        bool allOk = std::all_of(res.begin(), res.end(), [](const Result& r) { return r.ok; });
        uintmax_t got = 0;
        for (const auto& r : res) got += r.bytes;
        double secs = elapsed();
        if (allOk && tty) {
            draw_bar(got, grand > 0 ? grand : (long long)got, secs);
            std::cerr << "\n";
            live = false;
        } else if (allOk) {
            char t[32];
            std::snprintf(t, sizeof(t), "%.1fs", secs);
            std::cout << std::string(13, ' ') << log::dim(human_bytes((double)got) + " in " + t) << "\n";
        }
    }
    if (live) std::cerr << "\r\x1b[2K" << std::flush;
    return res;
}

// Fetch one file; see `Item` for `label` / `sizeHint`.
inline Result download(const std::string& url, const fs::path& out,
                       const std::string& label = "", long long sizeHint = -1,
                       bool stepLine = true) {
    return download_many({{url, out, label, sizeHint}}, stepLine)[0];
}

// Why a download failed, in words.
inline std::string describe(const Result& r) {
    switch (r.curlRc) {
        case 0:  break;
        case -1:
        case 127: return "couldn't run curl (is it installed?)";
        case 6:  return "couldn't resolve host (offline?)";
        case 7:  return "couldn't connect to the server";
        case 28: return "timed out";
        case 35: case 51: case 58: case 60:
                 return "TLS / certificate error (curl " + std::to_string(r.curlRc) + ")";
        default: return "network error (curl " + std::to_string(r.curlRc) + ")";
    }
    if (r.http == 404) return "not found (HTTP 404)";
    if (r.http == 403) return "forbidden (HTTP 403 — GitHub rate limit?)";
    return "HTTP " + std::to_string(r.http);
}

}  // namespace net

// ---------------------- Tiny TOML-ish manifest parser ----------------------
// Supports:
//   name = "pretty"
//   version = "0.1.0"
//   [deps]
//   pretty = "github.com/foo/pretty@v0.1.0"
// Comments start with #. No nested tables beyond [deps]. Plenty for v1.

struct Manifest {
    std::string name;
    std::string version = "0.0.0";
    std::string description;
    std::string author;
    std::string license;
    std::string repository;        // git URL where this package lives
    std::string homepage;          // optional documentation/landing URL
    std::string entry;             // optional entry point override (relative path)
    std::string quirk_version;     // compiler version constraint (e.g. ">=0.2.0")
    // deps[name] = "github.com/foo/bar@v0.1.0"
    std::vector<std::pair<std::string, std::string>> deps;
    std::vector<std::pair<std::string, std::string>> dev_deps;
    std::vector<std::pair<std::string, std::string>> scripts;  // name → command
    // Sections this file doesn't read ([build] — `quirk build`'s — and any
    // other): their lines kept as written, so rewriting the manifest
    // (`quirk install`) doesn't lose them.
    std::vector<std::pair<std::string, std::vector<std::string>>> other_sections;
};

static std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

static std::string unquote(std::string s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        return s.substr(1, s.size() - 2);
    return s;
}

static bool read_manifest(const std::string& path, Manifest& out) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::string line;
    std::string section;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        bool known = section.empty() || section == "deps" || section == "dev-deps" || section == "scripts";
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            section = t.substr(1, t.size() - 2);
            if (!(section == "deps" || section == "dev-deps" || section == "scripts"))
                out.other_sections.push_back({section, {}});
            continue;
        }
        if (!known) {
            if (!t.empty()) out.other_sections.back().second.push_back(trim(line));
            continue;
        }
        if (t.empty() || t[0] == '#') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(t.substr(0, eq));
        std::string val = unquote(trim(t.substr(eq + 1)));
        if (section.empty()) {
            if      (key == "name")          out.name = val;
            else if (key == "version")       out.version = val;
            else if (key == "description")   out.description = val;
            else if (key == "author")        out.author = val;
            else if (key == "license")       out.license = val;
            else if (key == "repository")    out.repository = val;
            else if (key == "homepage")      out.homepage = val;
            else if (key == "entry")         out.entry = val;
            else if (key == "quirk-version") out.quirk_version = val;
        } else if (section == "deps") {
            out.deps.emplace_back(key, val);
        } else if (section == "dev-deps") {
            out.dev_deps.emplace_back(key, val);
        } else if (section == "scripts") {
            out.scripts.emplace_back(key, val);
        }
    }
    return true;
}

static void write_manifest(const std::string& path, const Manifest& m) {
    std::ofstream out(path);
    out << "name          = \"" << m.name << "\"\n";
    out << "version       = \"" << m.version << "\"\n";
    if (!m.description.empty())   out << "description   = \"" << m.description   << "\"\n";
    if (!m.author.empty())        out << "author        = \"" << m.author        << "\"\n";
    if (!m.license.empty())       out << "license       = \"" << m.license       << "\"\n";
    if (!m.repository.empty())    out << "repository    = \"" << m.repository    << "\"\n";
    if (!m.homepage.empty())      out << "homepage      = \"" << m.homepage      << "\"\n";
    if (!m.entry.empty())         out << "entry         = \"" << m.entry         << "\"\n";
    if (!m.quirk_version.empty()) out << "quirk-version = \"" << m.quirk_version << "\"\n";
    out << "\n[deps]\n";
    for (auto& d : m.deps) out << d.first << " = \"" << d.second << "\"\n";
    if (!m.dev_deps.empty()) {
        out << "\n[dev-deps]\n";
        for (auto& d : m.dev_deps) out << d.first << " = \"" << d.second << "\"\n";
    }
    if (!m.scripts.empty()) {
        out << "\n[scripts]\n";
        for (auto& s : m.scripts) out << s.first << " = \"" << s.second << "\"\n";
    }
    for (auto& sec : m.other_sections) {
        out << "\n[" << sec.first << "]\n";
        for (auto& l : sec.second) out << l << "\n";
    }
}

// Parse a package spec like "github.com/foo/bar@v0.1.0" into (url, ref, name).
struct PkgSpec {
    std::string url;       // "https://github.com/foo/bar.git"
    std::string ref;       // "v0.1.0" — may be empty
    std::string name;      // "bar" — derived from the URL's basename
    std::string original;  // raw spec
};

static PkgSpec parse_spec(const std::string& raw) {
    PkgSpec s; s.original = raw;
    std::string body = raw;
    size_t at = body.find('@');
    if (at != std::string::npos) {
        s.ref = body.substr(at + 1);
        body = body.substr(0, at);
    }
    // Accept short github.com/... form OR a full URL.
    if (body.find("://") == std::string::npos) {
        s.url = "https://" + body + ".git";
    } else {
        s.url = body;
        if (s.url.size() < 4 || s.url.substr(s.url.size() - 4) != ".git") s.url += ".git";
    }
    // Name is the last segment of the URL minus .git.
    std::string tmp = body;
    auto slash = tmp.find_last_of('/');
    s.name = slash == std::string::npos ? tmp : tmp.substr(slash + 1);
    if (s.name.size() > 4 && s.name.substr(s.name.size() - 4) == ".git")
        s.name = s.name.substr(0, s.name.size() - 4);
    return s;
}

// ---------------------- Semver-lite parsing + matching --------------------
// Parse "1.2.3" / "1.2" / "1" into a 3-element vector, missing components 0.
// Anything after a `-` or `+` is treated as pre-release/build metadata and
// dropped — comparisons consider only MAJOR.MINOR.PATCH.
static std::vector<int> parse_version(const std::string& s) {
    std::vector<int> out{0, 0, 0};
    std::string core = s;
    for (char trim : {'-', '+'}) {
        auto p = core.find(trim);
        if (p != std::string::npos) core = core.substr(0, p);
    }
    size_t i = 0;
    for (int slot = 0; slot < 3 && i < core.size(); slot++) {
        int v = 0;
        while (i < core.size() && std::isdigit((unsigned char)core[i])) {
            v = v * 10 + (core[i] - '0');
            i++;
        }
        out[slot] = v;
        if (i < core.size() && core[i] == '.') i++;
    }
    return out;
}

// -1/0/+1 in the spirit of strcmp.
static int compare_versions(const std::string& a, const std::string& b) {
    auto va = parse_version(a), vb = parse_version(b);
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

// Match a version against a single clause like ">=1.0", "<2.0", "=1.5", "1.5".
// A bare version (no operator) is treated as `==`.
static bool match_clause(const std::string& version, const std::string& clauseRaw) {
    std::string clause = clauseRaw;
    // strip whitespace
    auto trimSp = [](std::string& s) {
        while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
        while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    };
    trimSp(clause);
    if (clause.empty()) return true;
    std::string op = "=";
    std::string val = clause;
    auto consume = [&](const std::string& tok) -> bool {
        if (clause.rfind(tok, 0) == 0) { op = tok; val = clause.substr(tok.size()); return true; }
        return false;
    };
    consume(">=") || consume("<=") || consume("==") || consume("!=")
        || consume(">") || consume("<") || consume("=");
    trimSp(val);
    int cmp = compare_versions(version, val);
    if (op == "=" || op == "==") return cmp == 0;
    if (op == "!=")              return cmp != 0;
    if (op == ">=")              return cmp >= 0;
    if (op == "<=")              return cmp <= 0;
    if (op == ">")               return cmp >  0;
    if (op == "<")               return cmp <  0;
    return false;
}

// Match against a comma-separated AND of clauses, e.g. ">=1.0,<2.0".
static bool version_satisfies(const std::string& version, const std::string& range) {
    if (range.empty()) return true;
    size_t i = 0;
    while (i < range.size()) {
        auto comma = range.find(',', i);
        std::string clause = (comma == std::string::npos)
            ? range.substr(i)
            : range.substr(i, comma - i);
        if (!match_clause(version, clause)) return false;
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return true;
}

// Walk up from `start` looking for the nearest `quirk.toml`. Returns the
// directory containing it, or empty if none is found before the filesystem
// root. `start` can be a file or directory path.
static fs::path find_project_root(fs::path start) {
    std::error_code ec;
    fs::path p = fs::absolute(start, ec);
    if (ec) return {};
    if (fs::is_regular_file(p)) p = p.parent_path();
    while (!p.empty()) {
        if (fs::exists(p / "quirk.toml")) return p;
        fs::path parent = p.parent_path();
        if (parent == p) break;
        p = parent;
    }
    return {};
}

// For a given source file, return the package name declared in the nearest
// ancestor `quirk.toml`, or empty if none. Used so that `use slug` from
// inside the slug project resolves to its own src/, and so functions defined
// in slug/src/index.quirk get `Slug_*` linkage names without needing the file
// to live under libs/ or packages/.
//
// Only the library's own sources count — `src/...`, `<name>/...` or a
// top-level `<name>.qk` (the layouts resolve_self_package loads). A test or
// example inside the project is a separate program: it gets its own prefix,
// or its `define open(...)` and the library's `open` both became
// `<Name>$open` and one silently replaced the other.
static std::string project_name_for_file(const std::string& filePath) {
    fs::path root = find_project_root(filePath);
    if (root.empty()) return "";
    Manifest m;
    if (!read_manifest((root / "quirk.toml").string(), m)) return "";
    std::error_code ec;
    fs::path rel = fs::relative(fs::absolute(filePath, ec), fs::absolute(root, ec), ec);
    if (ec || rel.empty()) return "";
    std::string first = rel.begin()->string();
    bool topLevelFile = std::next(rel.begin()) == rel.end();
    if (first == "src" || first == m.name) return m.name;
    if (topLevelFile && rel.stem().string() == m.name) return m.name;
    return "";
}

// A file of a project (a `quirk.toml` above it) as a name part: its path
// from the project's folder without the extension, '/' and anything not a
// letter or digit as '_' ("src/editors/tabs.qk" → "src_editors_tabs");
// "" for a file outside any project. User functions' linkage names carry
// it, so two files' `define _icon()` are two functions (the project's name
// alone made every file's `_icon` the same `Proj$_icon`: one replaced the other).
static std::string project_file_tag(const std::string& filePath) {
    fs::path root = find_project_root(filePath);
    if (root.empty()) return "";
    std::error_code ec;
    fs::path rel = fs::relative(fs::absolute(filePath, ec), fs::absolute(root, ec), ec);
    if (ec || rel.empty()) return "";
    std::string s = rel.replace_extension().generic_string();
    for (auto& c : s) {
        if (!std::isalnum((unsigned char)c)) c = '_';
    }
    return s;
}

// Resolve a `use <name>` to a file inside a project rooted at a `quirk.toml`
// whose `name = <name>`. Walks up from `relativeTo` to find that manifest,
// then probes the conventional entry-point layouts. Returns empty if no
// match. Lets a library import itself from anywhere inside its own repo
// — the in-tree equivalent of `pip install -e .`.
inline std::string resolve_self_package(const std::string& moduleName,
                                        const std::string& relativeTo) {
    if (relativeTo.empty() || moduleName.empty()) return "";
    fs::path root = find_project_root(relativeTo);
    if (root.empty()) return "";
    Manifest m;
    if (!read_manifest((root / "quirk.toml").string(), m)) return "";
    if (m.name != moduleName) return "";

    for (const fs::path& stem : {
            root / "src" / "index",
            root / "src" / moduleName,
            root / moduleName,
            root / moduleName / "index",
         }) {
        for (const auto& candidate : quirk_src::variants(stem.string()))
            if (fs::exists(candidate)) return candidate;
    }
    return "";
}

// Get the current resolved revision of a checked-out repo.
static std::string git_head(const fs::path& dir) {
    std::string cmd = "git -C \"" + dir.string() + "\" rev-parse HEAD 2>/dev/null";
    FILE* pipe = qplat::popen_cmd(cmd.c_str(), "r");
    if (!pipe) return "";
    char buf[64]; std::string out;
    while (fgets(buf, sizeof(buf), pipe)) out += buf;
    pclose(pipe);
    return trim(out);
}

// ---------------------------- Operations ----------------------------------

// Resolve where the system-wide Quirk standard library lives. Tries, in order:
//   $QUIRK_HOME/lib/quirk
//   $QUIRK_HOME/packages           (1.0.8+ dev / install layout)
//   $QUIRK_HOME/libs               (pre-1.0.8 layout, kept for backward compat)
//   <bindir>/../packages           (dev tree: quirk-compiler/packages)
//   <bindir>/../libs               (legacy)
//   <bindir>/../lib/quirk          (installed tree: /usr/local/lib/quirk)
//   /usr/local/lib/quirk
//   /usr/lib/quirk
// Returns an empty path if none found.
static fs::path find_system_stdlib() {
    auto try_dir = [](const fs::path& p) -> bool {
        return fs::exists(p / "typing") || fs::exists(p / "console");
    };

    if (const char* env = std::getenv("QUIRK_HOME")) {
        fs::path h(env);
        if (try_dir(h / "lib" / "quirk")) return h / "lib" / "quirk";
        if (try_dir(h / "packages"))      return h / "packages";
        if (try_dir(h / "libs"))          return h / "libs";   // legacy
    }

    // Walk up from the running binary's path to find sibling packages/
    // (or legacy libs/). self_binary() does the platform-specific lookup.
    std::string exe = self_binary();
    if (!exe.empty() && exe != "quirk") {
        fs::path bin(exe);
        fs::path bindir = bin.parent_path();
        if (try_dir(bindir.parent_path() / "packages"))      return bindir.parent_path() / "packages";
        if (try_dir(bindir.parent_path() / "libs"))          return bindir.parent_path() / "libs";   // legacy
        if (try_dir(bindir.parent_path() / "lib" / "quirk")) return bindir.parent_path() / "lib" / "quirk";
    }

    for (const char* p : {"/usr/local/lib/quirk", "/usr/lib/quirk"}) {
        if (try_dir(p)) return fs::path(p);
    }
    return {};
}

// Best-effort path to the running `quirk` binary itself — used so the venv's
// `bin/quirk` can symlink back at the system install.
static fs::path find_quirk_binary() {
    std::string exe = self_binary();
    if (exe.empty() || exe == "quirk") return {};
    return fs::path(exe);
}

// Generated activate script. Sourced with `source <venv>/bin/activate` from
// bash/zsh; sets QUIRK_HOME, prepends bin/ to PATH, exposes a `deactivate`
// function that restores the previous environment.
static const char* activate_template() {
    return
        "# Source this from bash/zsh: `source <venv>/bin/activate`\n"
        "#\n"
        "# Sets QUIRK_HOME + VIRTUAL_ENV, prepends bin/ to PATH, prefixes PS1,\n"
        "# and exposes `deactivate` to undo it all. Re-activating from inside\n"
        "# another Quirk venv silently switches (the inner overrides the outer\n"
        "# without nesting state — mirrors `python -m venv`).\n"
        "\n"
        "_VENV_SCRIPT=\"${BASH_SOURCE[0]:-${(%):-%x}}\"\n"
        "_VENV_DIR=\"$(cd \"$(dirname \"$_VENV_SCRIPT\")/..\" && pwd)\"\n"
        "\n"
        "# If a Quirk venv is already active, switch cleanly instead of stacking.\n"
        "if [ -n \"${_OLD_QUIRK_HOME+x}\" ] && type deactivate >/dev/null 2>&1; then\n"
        "    if [ \"$QUIRK_HOME\" = \"$_VENV_DIR\" ] || [ \"$QUIRK_HOME\" = \"$(cygpath -m \"$_VENV_DIR\" 2>/dev/null)\" ]; then\n"
        "        unset _VENV_SCRIPT _VENV_DIR\n"
        "        return 0 2>/dev/null || exit 0\n"
        "    fi\n"
        "    # deactivate() unsets _VENV_DIR — stash it across the call.\n"
        "    _NEW_VENV_DIR=\"$_VENV_DIR\"\n"
        "    deactivate >/dev/null 2>&1\n"
        "    _VENV_DIR=\"$_NEW_VENV_DIR\"\n"
        "    unset _NEW_VENV_DIR\n"
        "fi\n"
        "\n"
        "export _OLD_QUIRK_HOME=\"${QUIRK_HOME-__UNSET__}\"\n"
        "export _OLD_PATH=\"$PATH\"\n"
        "export _OLD_PS1=\"${PS1-}\"\n"
        "\n"
        "# Git Bash / MSYS2 on Windows: quirk.exe wants C:/... paths, PATH stays POSIX.\n"
        "export QUIRK_HOME=\"$(cygpath -m \"$_VENV_DIR\" 2>/dev/null || printf '%s' \"$_VENV_DIR\")\"\n"
        "export VIRTUAL_ENV=\"$QUIRK_HOME\"     # conventional; tools like Starship pick this up\n"
        "export PATH=\"$_VENV_DIR/bin:$PATH\"\n"
        "if [ -z \"${QUIRK_VENV_DISABLE_PROMPT-}\" ]; then\n"
        "    export PS1=\"(quirk:$(basename \"$_VENV_DIR\")) $PS1\"\n"
        "fi\n"
        "hash -r 2>/dev/null              # drop cached command lookups\n"
        "\n"
        "deactivate() {\n"
        "    if [ \"$_OLD_QUIRK_HOME\" = \"__UNSET__\" ]; then\n"
        "        unset QUIRK_HOME\n"
        "    else\n"
        "        export QUIRK_HOME=\"$_OLD_QUIRK_HOME\"\n"
        "    fi\n"
        "    unset VIRTUAL_ENV\n"
        "    export PATH=\"$_OLD_PATH\"\n"
        "    export PS1=\"$_OLD_PS1\"\n"
        "    hash -r 2>/dev/null\n"
        "    unset _OLD_QUIRK_HOME _OLD_PATH _OLD_PS1 _VENV_DIR _VENV_SCRIPT\n"
        "    unset -f deactivate\n"
        "}\n";
}

// Windows: cmd.exe and PowerShell activation (bin/ is on PATH while
// active, so `deactivate` finds deactivate.bat in cmd; in PowerShell it's
// a function). bin/activate (bash) is still written — Git Bash uses it,
// and it marks the directory as a venv.
[[maybe_unused]] static const char* activate_bat_template() {
    return
        "@echo off\r\n"
        "rem Activate from cmd.exe:  <venv>\\bin\\activate.bat     (undo: deactivate)\r\n"
        "if defined _QUIRK_ACTIVE call \"%~dp0deactivate.bat\"\r\n"
        "set \"_QUIRK_ACTIVE=1\"\r\n"
        "set \"_OLD_QUIRK_PATH=%PATH%\"\r\n"
        "set \"_OLD_QUIRK_PROMPT=%PROMPT%\"\r\n"
        "set \"_OLD_QUIRK_HOME=%QUIRK_HOME%\"\r\n"
        "for %%I in (\"%~dp0..\") do set \"QUIRK_HOME=%%~fI\"\r\n"
        "set \"VIRTUAL_ENV=%QUIRK_HOME%\"\r\n"
        "set \"PATH=%QUIRK_HOME%\\bin;%PATH%\"\r\n"
        "if not defined PROMPT set \"PROMPT=$P$G\"\r\n"
        "if not defined QUIRK_VENV_DISABLE_PROMPT for %%I in (\"%QUIRK_HOME%\") do set \"PROMPT=(quirk:%%~nxI) %PROMPT%\"\r\n";
}

[[maybe_unused]] static const char* deactivate_bat_template() {
    return
        "@echo off\r\n"
        "rem Undo activate.bat.\r\n"
        "if not defined _QUIRK_ACTIVE goto :eof\r\n"
        "set \"PATH=%_OLD_QUIRK_PATH%\"\r\n"
        "set \"PROMPT=%_OLD_QUIRK_PROMPT%\"\r\n"
        "set \"QUIRK_HOME=%_OLD_QUIRK_HOME%\"\r\n"
        "set \"VIRTUAL_ENV=\"\r\n"
        "set \"_OLD_QUIRK_PATH=\"\r\n"
        "set \"_OLD_QUIRK_PROMPT=\"\r\n"
        "set \"_OLD_QUIRK_HOME=\"\r\n"
        "set \"_QUIRK_ACTIVE=\"\r\n";
}

[[maybe_unused]] static const char* activate_ps1_template() {
    return
        "# Activate from PowerShell:  . <venv>\\bin\\Activate.ps1     (undo: deactivate)\r\n"
        "# If scripts are blocked: Set-ExecutionPolicy -Scope CurrentUser RemoteSigned\r\n"
        "if (Get-Command deactivate -CommandType Function -ErrorAction SilentlyContinue) { deactivate }\r\n"
        "$global:_QUIRK_OLD_PATH = $env:PATH\r\n"
        "$global:_QUIRK_OLD_HOME = $env:QUIRK_HOME\r\n"
        "$_quirkVenv = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path\r\n"
        "$env:QUIRK_HOME = $_quirkVenv\r\n"
        "$env:VIRTUAL_ENV = $_quirkVenv\r\n"
        "$env:PATH = (Join-Path $_quirkVenv 'bin') + [IO.Path]::PathSeparator + $env:PATH\r\n"
        "Remove-Variable _quirkVenv\r\n"
        "if (-not $env:QUIRK_VENV_DISABLE_PROMPT) {\r\n"
        "    Copy-Item function:prompt function:global:_quirk_old_prompt\r\n"
        "    function global:prompt { '(quirk:' + (Split-Path $env:VIRTUAL_ENV -Leaf) + ') ' + (_quirk_old_prompt) }\r\n"
        "}\r\n"
        "function global:deactivate {\r\n"
        "    $env:PATH = $global:_QUIRK_OLD_PATH\r\n"
        "    if ($global:_QUIRK_OLD_HOME) { $env:QUIRK_HOME = $global:_QUIRK_OLD_HOME }\r\n"
        "    else { Remove-Item env:QUIRK_HOME -ErrorAction SilentlyContinue }\r\n"
        "    Remove-Item env:VIRTUAL_ENV -ErrorAction SilentlyContinue\r\n"
        "    if (Test-Path function:global:_quirk_old_prompt) {\r\n"
        "        Copy-Item function:global:_quirk_old_prompt function:global:prompt -Force\r\n"
        "        Remove-Item function:global:_quirk_old_prompt\r\n"
        "    }\r\n"
        "    Remove-Variable -Scope Global _QUIRK_OLD_PATH, _QUIRK_OLD_HOME -ErrorAction SilentlyContinue\r\n"
        "    Remove-Item function:global:deactivate\r\n"
        "}\r\n";
}

// The command that activates `venvDir` in this platform's usual shell.
static std::string activate_hint(const std::string& venvDir) {
#ifdef _WIN32
    std::string d = venvDir;
    for (char& c : d) if (c == '/') c = '\\';
    return d + "\\bin\\activate.bat   (PowerShell: . " + d + "\\bin\\Activate.ps1)";
#else
    return "source " + venvDir + "/bin/activate";
#endif
}

// Write the venv's metadata file. Modeled on Python's pyvenv.cfg: a tiny
// k=v file that records who created the venv, when, and what it linked to.
// Read by `quirk env`, `quirk venv info`, and `quirk venv repair`.
static void write_venv_cfg(const fs::path& venvDir,
                           const fs::path& stdlib, const fs::path& binPath) {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", std::gmtime(&t));

    std::ofstream cfg(venvDir / "quirk-env.cfg");
    cfg << "# Quirk virtual environment — created by `quirk venv`.\n"
        << "# Inspect with `quirk env` or `quirk venv info`.\n"
        << "version        = " << QUIRK_VERSION << "\n"
        << "stdlib-version = " << QUIRK_VERSION << "\n"  // coupled today; explicit for forward-compat
        << "created        = " << buf << "Z\n"
        << "stdlib         = " << fs::absolute(stdlib).string() << "\n"
        << "binary         = " << (binPath.empty() ? "(unknown)" : fs::absolute(binPath).string()) << "\n";
}

// Parse the cfg back as a map. Tolerates blank lines, comments, and unknown
// keys (forward-compat).
static std::map<std::string, std::string> read_venv_cfg(const fs::path& venvDir) {
    std::map<std::string, std::string> out;
    std::ifstream in(venvDir / "quirk-env.cfg");
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        auto pos = line.find('#');
        if (pos != std::string::npos) line.erase(pos);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto trim = [](std::string& s) {
            while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
            while (!s.empty() && std::isspace((unsigned char)s.back()))  s.pop_back();
        };
        trim(k); trim(v);
        if (!k.empty()) out[k] = v;
    }
    return out;
}

// Materialise stdlib modules into the venv. v2.2.14+ uses *copies*
// rather than symlinks so the venv pins a specific compiler/stdlib
// version (matches Python's venv model). Each stdlib package is
// copy-recursed from the global stdlib root.
//
// Skip-if-exists is intentional for `quirk venv repair`: a stdlib
// entry already on disk is left alone unless `force` is true. `force`
// is set by `compiler update --in-venv` so an explicit upgrade can
// refresh stale content.
//
// Returns the number of NEW stdlib entries materialised this call.
static int sync_stdlib(const fs::path& venvDir, const fs::path& stdlib, bool force) {
    fs::path target = venvDir / "lib" / "quirk" / "stdlib";
    fs::create_directories(target);
    int created = 0;
    for (auto& entry : fs::directory_iterator(stdlib)) {
        if (!entry.is_directory()) continue;
        std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.' || name == "packages") continue;
        fs::path dest = target / name;
        std::error_code ec;
        // If a pre-2.2.14 symlink lives here, replace it with a real
        // copy on repair/upgrade so the venv stops following global.
        bool isStale = fs::is_symlink(dest, ec);
        if (fs::exists(dest, ec) && !force && !isStale) continue;
        if (isStale || (force && fs::exists(dest, ec)))
            fs::remove_all(dest, ec);
        fs::copy(entry.path(), dest,
                 fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (!ec) created++;
    }
    return created;
}

// Forward decl — definition lives below near the other registry code.
// Needed so the stale-stdlib-copy sweep in build_venv() can ask which
// names are stdlib packages without reordering the whole file.
static const std::map<std::string, std::string>& stdlib_registry();

// Internal: build the venv layout under `venvDir`. Used by `cmd_venv_new` and
// `cmd_venv_repair`. `repair` is true when called to fix an existing venv
// (won't overwrite the activate script unless missing).
static int build_venv(const fs::path& venvDir, bool repair) {
    fs::path stdlib = find_system_stdlib();
    if (stdlib.empty()) {
        log::err("cannot locate the Quirk standard library on this system");
        std::cerr << "    " << log::dim("(tried $QUIRK_HOME, sibling-of-binary, /usr/local/lib/quirk)") << "\n";
        return 1;
    }
    fs::path binPath = find_quirk_binary();

    fs::create_directories(venvDir / "bin");
    fs::create_directories(venvDir / "lib" / "quirk" / "site-packages");
    fs::create_directories(venvDir / "lib" / "quirk" / "stdlib");

    // Copy stdlib content into the venv (not symlink). v2.2.14+
    // pins each venv to a specific compiler/stdlib version. The
    // `force` flag is reserved for `compiler update --in-venv`;
    // venv create/repair only fills in missing entries.
    int linked = sync_stdlib(venvDir, stdlib, /*force=*/false);

    // On repair, two layout migrations:
    //   1. Pre-2.2.8 frozen copies of stdlib packages in EITHER the
    //      legacy packages/ or the new site-packages/. Same hazard
    //      (shadow the stdlib symlink); sweep them.
    //   2. Pre-2.2.11 venvs only have packages/, not site-packages/.
    //      Move every remaining (non-stdlib, user-installed) entry to
    //      site-packages/ so the Python-strict resolver picks it up.
    //      The legacy packages/ entry stays in the resolver as a
    //      fallback during the transition, but new installs land in
    //      site-packages/ only.
    int sweptStale = 0;
    int migrated   = 0;
    if (repair) {
        fs::path siteDir = venvDir / "lib" / "quirk" / "site-packages";
        fs::path pkgDir  = venvDir / "lib" / "quirk" / "packages";
        const auto& reg = stdlib_registry();
        std::error_code ec;
        // (1) Sweep stale stdlib copies from BOTH dirs.
        for (const auto& [name, _url] : reg) {
            for (const fs::path& dir : {pkgDir, siteDir}) {
                fs::path stale = dir / name;
                if (fs::exists(stale, ec)) {
                    fs::remove_all(stale, ec);
                    if (!ec) sweptStale++;
                }
            }
        }
        // (2) Migrate remaining packages/ entries → site-packages/.
        if (fs::exists(pkgDir, ec) && fs::is_directory(pkgDir, ec)) {
            for (auto& entry : fs::directory_iterator(pkgDir, ec)) {
                fs::path src = entry.path();
                fs::path dst = siteDir / src.filename();
                if (fs::exists(dst, ec)) continue;  // site-packages already has it
                fs::rename(src, dst, ec);
                if (!ec) migrated++;
            }
            // Remove the old packages/ if it's empty now.
            if (fs::is_empty(pkgDir, ec)) fs::remove(pkgDir, ec);
        }
    }

    // Copy the compiler + runtime into the venv (v2.2.14+). Each venv
    // owns a real binary and runtime.so so `quirk compiler update`
    // from inside touches only this venv. On repair we replace pre-
    // 2.2.14 symlinks with a real copy of whatever the current
    // global compiler is; subsequent updates from outside the venv
    // no longer leak in. Permission bits are preserved by
    // fs::copy_file's default behavior.
    auto install_bin = [&](const fs::path& from, const fs::path& to) {
        std::error_code ec;
        if (fs::is_symlink(to) || fs::exists(to)) fs::remove(to, ec);
        fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            // Preserve the +x bit on the binary.
            fs::permissions(to,
                fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec
                                     | fs::perms::others_read | fs::perms::others_exec,
                fs::perm_options::replace, ec);
        }
    };
    if (!binPath.empty()) {
#ifdef _WIN32
        // quirk.exe plus every DLL beside it: runtime.dll and what it
        // loads (GC, pthreads, OpenSSL, ...), and runtime.lib for `-o`.
        install_bin(binPath, venvDir / "bin" / "quirk.exe");
        std::error_code dec;
        for (auto& e : fs::directory_iterator(binPath.parent_path(), dec)) {
            std::string ext = e.path().extension().string();
            for (char& c : ext) c = (char)std::tolower((unsigned char)c);
            if (ext == ".dll" || e.path().filename() == "runtime.lib")
                install_bin(e.path(), venvDir / "bin" / e.path().filename());
        }
#else
        install_bin(binPath, venvDir / "bin" / "quirk");
        fs::path rt = binPath.parent_path() / "runtime.so";
        if (fs::exists(rt)) install_bin(rt, venvDir / "bin" / "runtime.so");
#endif
    }

    // Always (re)write the activate script — it's small and may have changed
    // between compiler versions.
    {
        std::ofstream activate(venvDir / "bin" / "activate", std::ios::binary);
        activate << activate_template();
#ifdef _WIN32
        std::ofstream(venvDir / "bin" / "activate.bat", std::ios::binary) << activate_bat_template();
        std::ofstream(venvDir / "bin" / "deactivate.bat", std::ios::binary) << deactivate_bat_template();
        std::ofstream(venvDir / "bin" / "Activate.ps1", std::ios::binary) << activate_ps1_template();
#endif
    }

    // .gitignore so the venv is auto-ignored if added to a repo without one.
    if (!fs::exists(venvDir / ".gitignore")) {
        std::ofstream gi(venvDir / ".gitignore");
        gi << "*\n";  // mirror python -m venv: ignore everything inside
    }

    // Cfg always rewritten (records *current* compiler version + paths).
    write_venv_cfg(venvDir, stdlib, binPath);

    std::string detail = std::to_string(linked) + " new stdlib link(s)";
    if (sweptStale > 0)
        detail += ", swept " + std::to_string(sweptStale) + " stale stdlib copy(ies)";
    if (migrated > 0)
        detail += ", migrated " + std::to_string(migrated) + " packages/ → site-packages/";
    log::ok(std::string(repair ? "repaired" : "created") + " " + venvDir.string()
            + log::dim("  (" + detail + ")"));
    return 0;
}

// `quirk venv new <name>` — create a new venv.
static int cmd_venv_new(const std::vector<std::string>& args) {
    if (args.empty()) {
        log::err("need a directory name (e.g. `quirk venv .venv`)");
        return 1;
    }
    fs::path venvDir = args[0];
    if (fs::exists(venvDir)) {
        log::err("'" + venvDir.string() + "' already exists");
        std::cerr << "    " << log::dim("use `quirk venv repair " + venvDir.string()
                                        + "` to fix symlinks in place") << "\n";
        return 1;
    }
    if (build_venv(venvDir, /*repair=*/false) != 0) return 1;
    std::cout << "Activate with:\n"
              << "    " << log::bold(activate_hint(venvDir.string())) << "\n";
    return 0;
}

// `quirk venv repair [<path>]` — recreate symlinks + cfg in an existing venv.
// Useful after upgrading the compiler or moving the venv.
static int cmd_venv_repair(const std::vector<std::string>& args) {
    fs::path venvDir = args.empty() ? fs::path(".venv") : fs::path(args[0]);
    if (!fs::is_directory(venvDir)) {
        log::err("'" + venvDir.string() + "' is not a directory");
        return 1;
    }
    // Sanity-check: this should look like a venv (or about to be).
    if (!fs::exists(venvDir / "bin") && !fs::exists(venvDir / "lib" / "quirk")) {
        log::err("'" + venvDir.string() + "' doesn't look like a Quirk venv");
        std::cerr << "    " << log::dim("(no bin/ or lib/quirk/ — use `quirk venv new` to create it)") << "\n";
        return 1;
    }
    return build_venv(venvDir, /*repair=*/true);
}

// `quirk venv info [<path>]` — dump the cfg + a few derived stats.
static int cmd_venv_info(const std::vector<std::string>& args) {
    fs::path venvDir;
    if (!args.empty()) venvDir = args[0];
    else if (const char* h = std::getenv("QUIRK_HOME"); h && fs::exists(fs::path(h) / "bin" / "activate"))
        venvDir = h;
    else if (fs::is_directory(".venv")) venvDir = ".venv";
    else {
        log::err("no venv path given and no active venv");
        std::cerr << "    " << log::dim("usage: quirk venv info <path>") << "\n";
        return 1;
    }
    venvDir = fs::absolute(venvDir);
    if (!fs::exists(venvDir / "bin" / "activate")) {
        log::err("'" + venvDir.string() + "' is not a Quirk venv");
        return 1;
    }
    auto cfg = read_venv_cfg(venvDir);

    auto kv = [](const std::string& k, const std::string& v) {
        std::cout << log::dim(k + std::string(12 - k.size(), ' ')) << v << "\n";
    };
    kv("path:",     venvDir.string());
    kv("created:",  cfg.count("created") ? cfg["created"] : log::dim("(unknown — pre-cfg venv; run `quirk venv repair`)"));
    kv("compiler:", cfg.count("version") ? cfg["version"] : log::dim("(unknown)"));
    kv("stdlib v:", cfg.count("stdlib-version") ? cfg["stdlib-version"]
                  : cfg.count("version")        ? cfg["version"] + log::dim("  (coupled to compiler)")
                  : log::dim("(unknown)"));
    kv("stdlib:",   cfg.count("stdlib")  ? cfg["stdlib"]  : log::dim("(unknown)"));
    kv("binary:",   cfg.count("binary")  ? cfg["binary"]  : log::dim("(unknown)"));

    // Health check: are the symlinks still alive?
    fs::path qkBin = venvDir / "bin" / "quirk";
    std::string binStatus;
    if (!fs::is_symlink(qkBin))             binStatus = std::string(log::YELLOW()) + "missing" + log::RESET();
    else if (!fs::exists(qkBin))            binStatus = std::string(log::RED()) + "broken (target gone)" + log::RESET();
    else                                    binStatus = std::string(log::GREEN()) + "ok" + log::RESET();
    kv("bin/quirk:", binStatus);

    // Count stdlib + package symlinks.
    int stdlibCount = 0, brokenStdlib = 0;
    if (fs::is_directory(venvDir / "lib" / "quirk" / "stdlib")) {
        for (auto& e : fs::directory_iterator(venvDir / "lib" / "quirk" / "stdlib")) {
            stdlibCount++;
            if (fs::is_symlink(e.path()) && !fs::exists(e.path())) brokenStdlib++;
        }
    }
    int pkgCount = 0;
    if (fs::is_directory(venvDir / "lib" / "quirk" / "packages")) {
        for (auto& e : fs::directory_iterator(venvDir / "lib" / "quirk" / "packages")) {
            std::string fn = e.path().filename().string();
            if (fn.empty() || fn[0] == '.') continue;
            if (fn.size() > 10 && fn.substr(fn.size() - 10) == ".dist-info") continue;
            pkgCount++;
        }
    }
    std::string sl = std::to_string(stdlibCount) + " linked";
    if (brokenStdlib > 0) sl += std::string(log::RED()) + " (" + std::to_string(brokenStdlib) + " broken)" + log::RESET();
    kv("stdlib mods:", sl);
    kv("packages:", std::to_string(pkgCount) + " installed");

    if (brokenStdlib > 0 || (fs::is_symlink(qkBin) && !fs::exists(qkBin))) {
        std::cout << "\n" << log::dim("Run `quirk venv repair " + venvDir.string()
                                      + "` to fix broken symlinks.") << "\n";
    }
    return 0;
}

// `quirk venv list` — find venvs under cwd (up to 3 levels deep), one per line.
static int cmd_venv_list() {
    auto looks_like_venv = [](const fs::path& p) {
        return fs::exists(p / "bin" / "activate")
            && (fs::is_directory(p / "lib" / "quirk") || fs::is_symlink(p / "bin" / "quirk"));
    };
    std::vector<fs::path> hits;
    std::function<void(const fs::path&, int)> walk = [&](const fs::path& root, int depth) {
        if (depth > 3) return;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(root, ec)) {
            if (ec) return;
            if (!e.is_directory(ec)) continue;
            std::string fn = e.path().filename().string();
            if (fn.empty() || fn == "node_modules" || fn == "packages") continue;
            // Hidden dirs only descended if they're themselves venv candidates
            // (i.e. .venv/) — saves us from grovelling through .git etc.
            if (fn[0] == '.' && !looks_like_venv(e.path())) continue;
            if (looks_like_venv(e.path())) {
                hits.push_back(fs::relative(e.path(), fs::current_path()));
                continue;          // don't descend into a venv
            }
            walk(e.path(), depth + 1);
        }
    };
    walk(fs::current_path(), 0);

    if (hits.empty()) {
        std::cout << "No venvs found under " << fs::current_path().string() << "\n";
        return 0;
    }
    const char* active = std::getenv("QUIRK_HOME");
    std::string activeAbs;
    if (active && fs::exists(fs::path(active) / "bin" / "activate"))
        activeAbs = fs::absolute(active).string();

    std::cout << log::bold(std::to_string(hits.size()) + " venv(s) under " + fs::current_path().string()) << ":\n";
    for (auto& h : hits) {
        std::string mark = "  ";
        if (!activeAbs.empty() && fs::absolute(h).string() == activeAbs) {
            mark = std::string("  ") + log::GREEN() + "*" + log::RESET() + " ";
        }
        auto cfg = read_venv_cfg(h);
        std::cout << mark << h.string();
        if (cfg.count("version")) std::cout << log::dim("  (compiler " + cfg["version"] + ")");
        std::cout << "\n";
    }
    return 0;
}

// Top-level `quirk venv ...` dispatch — subcommands or back-compat bare name.
static int cmd_venv(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
        std::cout <<
            "Virtual environments:\n"
            "  quirk venv new <path>          create a new venv\n"
            "  quirk venv list                find venvs under cwd          (alias: -l, --list)\n"
            "  quirk venv info [<path>]       show metadata + symlink health\n"
            "  quirk venv repair [<path>]     re-link stdlib/binary, refresh cfg\n"
            "  quirk venv <path>              shorthand for `venv new <path>`\n"
            "\n"
            "Activate with `source <path>/bin/activate`; deactivate with `deactivate`.\n";
        return 0;
    }
    const std::string& sub = args[0];
    std::vector<std::string> tail(args.begin() + 1, args.end());
    if (sub == "list" || sub == "-l" || sub == "--list") return cmd_venv_list();
    if (sub == "info")                                  return cmd_venv_info(tail);
    if (sub == "repair")                                return cmd_venv_repair(tail);
    if (sub == "new")                                   return cmd_venv_new(tail);
    // Back-compat: `quirk venv <path>` ≡ `quirk venv new <path>`.
    return cmd_venv_new(args);
}

// Prompt the user with an optional default. Empty input keeps the default.
// `--yes`/`-y` callers bypass this entirely.
static std::string prompt_default(const std::string& label, const std::string& def) {
    std::cout << label;
    if (!def.empty()) std::cout << " (" << def << ")";
    std::cout << ": ";
    std::cout.flush();
    std::string line;
    if (!std::getline(std::cin, line)) return def;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    return line.empty() ? def : line;
}

// Best-effort guess at the user's name/email from `git config`. Returns
// "Name <email>" or empty if either is missing.
static std::string guess_author() {
    auto run = [](const std::string& cmd) -> std::string {
        FILE* p = qplat::popen_cmd(cmd.c_str(), "r");
        if (!p) return "";
        char buf[256]; std::string out;
        while (fgets(buf, sizeof(buf), p)) out += buf;
        pclose(p);
        return trim(out);
    };
    std::string name  = run("git config --get user.name 2>/dev/null");
    std::string email = run("git config --get user.email 2>/dev/null");
    if (name.empty() && email.empty()) return "";
    if (email.empty()) return name;
    if (name.empty())  return email;
    return name + " <" + email + ">";
}

// Best-effort guess at the repository URL from `git remote`.
static std::string guess_repo() {
    FILE* p = qplat::popen_cmd("git remote get-url origin 2>/dev/null", "r");
    if (!p) return "";
    char buf[512]; std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    pclose(p);
    return trim(out);
}

static int cmd_init(const std::vector<std::string>& args = {}) {
    fs::path mf = "quirk.toml";
    if (fs::exists(mf)) {
        std::cerr << "quirk.toml already exists.\n";
        return 1;
    }

    bool yes = false;
    bool lib = false;
    for (auto& a : args) {
        if (a == "-y" || a == "--yes") yes = true;
        else if (a == "--lib")         lib = true;
        else if (a == "--bin")         lib = false;  // explicit, matches default
    }

    Manifest m;
    m.name        = fs::current_path().filename().string();
    m.version     = "0.1.0";
    m.license     = "MIT";
    m.author      = guess_author();
    m.repository  = guess_repo();

    if (!yes) {
        std::cout << "This walks you through creating a quirk.toml.\n"
                  << "Press Enter to accept the (default) for each field.\n"
                  << "Use `quirk init -y` to skip the prompts.\n\n";
        m.name        = prompt_default("name",         m.name);
        m.version     = prompt_default("version",      m.version);
        m.description = prompt_default("description",  m.description);
        m.author      = prompt_default("author",       m.author);
        m.license     = prompt_default("license",      m.license);
        m.repository  = prompt_default("repository",   m.repository);
        m.homepage    = prompt_default("homepage",     m.homepage);
        m.entry       = prompt_default("entry point",  m.entry);
    }
    write_manifest(mf.string(), m);

    // Scaffold src/ + tests/ unless they already exist. Empty
    // dirs are worse than nothing, so we write a stub file in each
    // — `quirk run` and `quirk test` work immediately on a fresh
    // project without the user having to type anything.
    //
    //   default (--bin): src/index.quirk has a `main()` entry that
    //   prints a greet; tests/index_test.quirk exercises a helper.
    //
    //   --lib: src/index.quirk exposes a public function, no main;
    //   tests/index_test.quirk imports + asserts on it.
    std::error_code ec;
    fs::create_directories("src", ec);
    fs::create_directories("tests", ec);

    // New files get the preferred extension, but an existing entry / test
    // in either extension is left alone: writing `src/index.qk` next to a
    // `src/index.quirk` would silently shadow it.
    auto existing = [](const std::string& stem) -> std::string {
        for (const auto& v : quirk_src::variants(stem)) if (fs::exists(v)) return v;
        return "";
    };
    const std::string oldSrc = existing("src/index"), oldTest = existing("tests/index_test");
    const bool haveSrc = !oldSrc.empty(), haveTest = !oldTest.empty();
    fs::path srcFile  = haveSrc  ? fs::path(oldSrc)  : fs::path("src")   / ("index" + quirk_src::preferred());
    fs::path testFile = haveTest ? fs::path(oldTest) : fs::path("tests") / ("index_test" + quirk_src::preferred());

    if (!haveSrc) {
        std::ofstream out(srcFile);
        if (lib) {
            out << "// Library entry — public functions get re-exported from here.\n"
                << "//\n"
                << "// Pair with `from " << m.name << " use { greet }` once installed.\n\n"
                << "define greet(name: String) -> String {\n"
                << "    return \"Hello, ${name}!\"\n"
                << "}\n";
        } else {
            out << "// `quirk run` enters here. Move shared logic into helper\n"
                << "// modules next to this file and `use ./helper` when the\n"
                << "// project grows past one file.\n\n"
                << "define greet(name: String) -> String {\n"
                << "    return \"Hello, ${name}!\"\n"
                << "}\n\n"
                << "define main() -> void {\n"
                << "    print(greet(\"world\"))\n"
                << "}\n";
        }
    }

    if (!haveTest) {
        std::ofstream out(testFile);
        out << "use test\n"
            << "from test use { TestCase }\n\n"
            << "// `quirk test` discovers every `*_test.qk` under tests/.\n"
            << "// Add more TestCases below; each is a (name, lambda) pair.\n\n"
            << "define main() -> void {\n"
            << "    cases := [\n"
            << "        TestCase(\"placeholder\", fn() { test.assert_eq(1 + 1, 2) }),\n"
            << "    ]\n"
            << "    test.run_all(cases)\n"
            << "}\n";
    }

    std::cout << "\nCreated quirk.toml for project '" << m.name << "'"
              << (lib ? " (library)" : "") << ".\n"
              << "  " << srcFile.string() << "  — " << (lib ? "library entry" : "program entry (run with `quirk run`)")
              << (haveSrc ? " (already there)" : "") << "\n"
              << "  " << testFile.string() << "  — placeholder test (run with `quirk test`)"
              << (haveTest ? " (already there)" : "") << "\n";
    return 0;
}

// True when QUIRK_HOME points at an *activated venv* (as opposed to a dev
// tree or a stray export). Distinguished by the presence of bin/activate,
// which `quirk venv` writes but dev trees never have.
static bool is_active_venv() {
    const char* env = std::getenv("QUIRK_HOME");
    if (!env) return false;
    return fs::exists(fs::path(env) / "bin" / "activate");
}

// Resolve the user-global package dir (~/.quirk/packages/), creating the
// parent ~/.quirk/ if missing. Mirrors `pip install --user` / `cargo install`
// — user-scoped, no root needed, persists across projects.
static fs::path user_packages_dir() {
    const char* home = qplat::home_env();
    if (!home || !*home) return {};
    fs::path base = fs::path(home) / ".quirk" / "packages";
    std::error_code ec;
    fs::create_directories(base, ec);
    return base;
}

// Where new packages get installed:
//   1. Active venv (has bin/activate)  → $QUIRK_HOME/lib/quirk/packages/   (pip: venv wins)
//   2. Inside a project (quirk.toml at or above cwd)  → <project>/packages/  (npm: project-local)
//   3. Otherwise                        → ~/.quirk/packages/               (pip --user / cargo)
// System-wide /usr/local/... is reserved for stdlib & vendor; never for user installs.
static fs::path package_install_dir() {
    // 2.2.11+ installs land in site-packages/ to match Python's
    // convention and to make stdlib-vs-third-party visually obvious.
    // Old packages/ still exists in legacy venvs/projects and stays
    // readable via the resolver until `venv repair` migrates it.
    if (is_active_venv()) return fs::path(std::getenv("QUIRK_HOME")) / "lib" / "quirk" / "site-packages";
    fs::path proj = find_project_root(fs::current_path());
    if (!proj.empty()) return proj / "site-packages";
    fs::path userDir = user_packages_dir();
    if (!userDir.empty()) return userDir;
    return fs::path("site-packages");
}

// True when `spec` looks like a local filesystem path rather than a git spec.
// Accepts: absolute paths, ./relative, ../relative, ~user paths, the literal
// ".", and anything that already exists as a directory on disk.
static bool is_local_path(const std::string& spec) {
    if (spec.empty()) return false;
    if (spec[0] == '/' || spec[0] == '~' || spec[0] == '.') return true;
    // Bare directory name that exists relative to cwd
    std::error_code ec;
    return fs::is_directory(spec, ec);
}

// Split a spec into its package name (no @version, no path/git noise).
// Used by transitive resolution to dedup before doing any network work.
// Empty return = couldn't determine cheaply (caller should fall through
// to a real install and let `install_one` figure out the canonical name).
static std::string preview_name(const std::string& spec) {
    if (spec.empty()) return "";
    // Strip an @<version> suffix — but only when @ isn't part of an
    // ssh URL like `git@github.com:...` (which we don't currently support,
    // but cheap defensive code).
    std::string body = spec;
    auto at = body.find('@');
    if (at != std::string::npos && body.find("://") == std::string::npos
        && body.compare(0, 4, "git@") != 0) {
        body = body.substr(0, at);
    }
    if (is_local_path(body)) {
        // Read the local manifest's `name` if we can — that's authoritative.
        std::error_code ec;
        fs::path abs = fs::absolute(body, ec);
        Manifest m;
        if (!ec && read_manifest((abs / "quirk.toml").string(), m) && !m.name.empty())
            return m.name;
        // Fallback to the directory's basename.
        return fs::path(body).filename().string();
    }
    // Bare name (no slash, no protocol) — that IS the name.
    if (body.find('/') == std::string::npos && body.find("://") == std::string::npos)
        return body;
    // Looks git-like: defer to parse_spec.
    return parse_spec(spec).name;
}

// ----------------------------- Layout (Option B) ---------------------------
// Active installs are flat in `packages/`:
//   packages/<name>/                 ← active code (one version per package)
//   packages/<name>-<ver>.dist-info/ ← metadata sidecar (Name/Version/Installer)
//
// All versions ever fetched live in a cross-project cache:
//   ~/.quirk/cache/<name>-<ver>/
//
// `quirk install <name>@<ver>` checks the cache first; missing versions are
// downloaded (git) or copied (local path) into the cache once, then linked
// into packages/.

// ----------------------------- Registry / aliases --------------------------
// `quirk pkg install <name>` resolves <name> via two sources, in order:
//   1. ~/.quirk/aliases.toml         — user-local name → URL mappings
//   2. ~/.quirk/registry-cache.toml  — fetched from the central registry
//
// Both files use the same format: one `name = "url[@ref]"` per line.
//
// Local aliases let users define short names without any infrastructure.
// The central registry is optional and is fetched via `quirk pkg registry
// update`. The default registry URL can be overridden in ~/.quirk/config.toml.

static constexpr const char* DEFAULT_REGISTRY_URL =
    "https://raw.githubusercontent.com/quirk-pkg/registry/main/index.toml";

static fs::path quirk_home_dir() {
    const char* h = qplat::home_env();
    if (!h) return {};
    fs::path q = fs::path(h) / ".quirk";
    std::error_code ec;
    fs::create_directories(q, ec);
    return q;
}

static fs::path aliases_path()        { return quirk_home_dir() / "aliases.toml"; }
static fs::path registry_cache_path() { return quirk_home_dir() / "registry-cache.toml"; }
static fs::path config_path()         { return quirk_home_dir() / "config.toml"; }

// Tiny TOML kv reader: `key = "value"` lines, sections ignored.
static std::map<std::string, std::string> read_kv_file(const fs::path& path) {
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t.front() == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        out[trim(t.substr(0, eq))] = unquote(trim(t.substr(eq + 1)));
    }
    return out;
}

static void write_kv_file(const fs::path& path, const std::map<std::string, std::string>& kv,
                          const std::string& header = "") {
    std::ofstream out(path);
    if (!header.empty()) out << "# " << header << "\n\n";
    for (auto& kv2 : kv) out << kv2.first << " = \"" << kv2.second << "\"\n";
}

// Accept short forms for registry URLs and expand to a fetchable raw URL:
//   github.com/owner/repo               → https://raw.githubusercontent.com/owner/repo/main/index.toml
//   github.com/owner/repo@branch        → ...same with @branch on the path
//   github.com/owner/repo/path/file.toml → ...with that path appended
//   AlexVachon/quirk-registry           → github.com/AlexVachon/quirk-registry → expanded
// Fully-qualified URLs (anything with `://`) pass through unchanged.
static std::string expand_registry_url(const std::string& raw) {
    if (raw.empty()) return raw;
    if (raw.find("://") != std::string::npos) return raw;

    // `owner/repo` (no slashes inside) — assume GitHub.
    std::string body = raw;
    if (body.find("github.com/") != 0 && body.find('/') != std::string::npos
        && body.find('/') == body.rfind('/')) {
        body = "github.com/" + body;
    }
    if (body.rfind("github.com/", 0) != 0) {
        // Not a recognized shorthand; pass through.
        return raw;
    }

    std::string rest = body.substr(11);           // strip "github.com/"
    std::string branch = "main";
    auto at = rest.find('@');
    if (at != std::string::npos) {
        branch = rest.substr(at + 1);
        rest   = rest.substr(0, at);
    }

    // owner/repo               → owner/repo/<branch>/index.toml
    // owner/repo/path/to.toml  → owner/repo/<branch>/path/to.toml
    size_t slash1 = rest.find('/');
    size_t slash2 = (slash1 != std::string::npos) ? rest.find('/', slash1 + 1) : std::string::npos;
    std::string path = (slash2 == std::string::npos) ? "/index.toml"
                                                     : "/" + rest.substr(slash2 + 1);
    std::string ownerRepo = (slash2 == std::string::npos) ? rest : rest.substr(0, slash2);
    return "https://raw.githubusercontent.com/" + ownerRepo + "/" + branch + path;
}

// Resolved registry URL — user override in ~/.quirk/config.toml, else default.
static std::string resolve_registry_url() {
    auto cfg = read_kv_file(config_path());
    auto it = cfg.find("registry");
    if (it != cfg.end()) return expand_registry_url(it->second);
    return expand_registry_url(DEFAULT_REGISTRY_URL);
}

// Compiler-shipped registry of stdlib package repos. Falls in *after*
// user aliases and the cached external registry, so a user override
// (`quirk pkg registry add typing github.com/me/my-typing-fork`)
// always wins. Without this map, `quirk pkg install typing` would
// fail with "couldn't resolve" since stdlib names aren't in the
// public registry index.
//
// Versioning model: the URL is the canonical home of each stdlib
// package. The latest tag in that repo is what `quirk pkg install
// <name>` resolves to. A pinned `<name>@<ver>` install uses the same
// URL with a tag override. The bundled stdlib in `<QUIRK_HOME>/
// packages/<name>/` is the offline fallback at `use <name>` time —
// it stays in place so first-runs and disconnected installs work
// out of the box.
//
// Updating this map is the only step needed when a new stdlib
// package gets its own repo. Compiler rebuild + ship; users with the
// new compiler can `quirk pkg install` the new name.
static const std::map<std::string, std::string>& stdlib_registry() {
    static const std::map<std::string, std::string> reg = {
        // v1.4: pilot (argparse).
        // v1.5: completed the split — every stdlib package below this
        // line ships as github.com/AlexVachon/quirk-<name>@v1.0.0 with
        // the same source as the bundled compiler copy. Adding a new
        // stdlib package = one line here + the GitHub repo.
        {"argparse",   "github.com/AlexVachon/quirk-argparse"},
        {"console",    "github.com/AlexVachon/quirk-console"},
        {"crypto",     "github.com/AlexVachon/quirk-crypto"},
        {"csv",        "github.com/AlexVachon/quirk-csv"},
        {"datetime",   "github.com/AlexVachon/quirk-datetime"},
        {"debug",      "github.com/AlexVachon/quirk-debug"},
        {"encoding",   "github.com/AlexVachon/quirk-encoding"},
        {"fs",         "github.com/AlexVachon/quirk-fs"},
        {"io",         "github.com/AlexVachon/quirk-io"},
        {"itertools",  "github.com/AlexVachon/quirk-itertools"},
        {"live",       "github.com/AlexVachon/quirk-live"},
        {"lsp",        "github.com/AlexVachon/quirk-lsp"},
        {"ls",         "github.com/AlexVachon/quirk-ls"},
        {"math",       "github.com/AlexVachon/quirk-math"},
        {"net",        "github.com/AlexVachon/quirk-net"},
        {"process",    "github.com/AlexVachon/quirk-process"},
        {"prompt",     "github.com/AlexVachon/quirk-prompt"},
        {"pty",        "github.com/AlexVachon/quirk-pty"},
        {"random",     "github.com/AlexVachon/quirk-random"},
        {"regex",      "github.com/AlexVachon/quirk-regex"},
        {"sqlite",     "github.com/AlexVachon/quirk-sqlite"},
        {"statistics", "github.com/AlexVachon/quirk-statistics"},
        {"sys",        "github.com/AlexVachon/quirk-sys"},
        {"test",       "github.com/AlexVachon/quirk-test"},
        {"time",       "github.com/AlexVachon/quirk-time"},
        {"toml",       "github.com/AlexVachon/quirk-toml"},
        {"typing",     "github.com/AlexVachon/quirk-typing"},
        {"ui",         "github.com/AlexVachon/quirk-ui"},
        {"url",        "github.com/AlexVachon/quirk-url"},
        {"uuid",       "github.com/AlexVachon/quirk-uuid"},
        {"web",        "github.com/AlexVachon/quirk-web"},
        {"window",     "github.com/AlexVachon/quirk-window"},
    };
    return reg;
}

// Look up <name> in user aliases first, then the cached registry,
// then the compiler-shipped stdlib registry. Returns the URL/spec
// the user should install, or empty if not found.
static void refresh_registry_index(bool force);

static std::string registry_lookup(const std::string& name) {
    auto aliases = read_kv_file(aliases_path());
    auto it = aliases.find(name);
    if (it != aliases.end()) return it->second;
    auto cache = read_kv_file(registry_cache_path());
    it = cache.find(name);
    if (it != cache.end()) return it->second;
    const auto& stdlib = stdlib_registry();
    auto sit = stdlib.find(name);
    if (sit != stdlib.end()) return sit->second;
    return "";
}

// Forward decl: cache_dir() is defined further down, but tag-discovery
// helpers below need the path.
static fs::path cache_dir();

// ----------------------- Lockfile (quirk.lock) -------------------------
// Records the exact source + commit each package resolved to, so a second
// machine installing from the same manifest gets bit-identical results.

struct LockEntry {
    std::string name;
    std::string version;
    std::string source;   // verbatim spec the user/manifest wrote
    std::string commit;   // git SHA, empty for non-git installs
    bool operator==(const LockEntry& o) const {
        return name == o.name && version == o.version
            && source == o.source && commit == o.commit;
    }
    bool operator!=(const LockEntry& o) const { return !(*this == o); }
};

// Read quirk.lock as a name-indexed map. Returns empty if no lock or unparseable.
static std::map<std::string, LockEntry> read_lockfile(const fs::path& path) {
    std::map<std::string, LockEntry> out;
    std::ifstream in(path);
    if (!in) return out;
    LockEntry cur;
    bool inPkg = false;
    auto flush = [&]() {
        if (inPkg && !cur.name.empty()) out[cur.name] = cur;
        cur = LockEntry{};
        inPkg = false;
    };
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        if (t == "[[package]]") { flush(); inPkg = true; continue; }
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(t.substr(0, eq));
        std::string v = unquote(trim(t.substr(eq + 1)));
        if (!inPkg) continue;   // ignore top-level keys (e.g. `version = 1`)
        if      (k == "name")    cur.name    = v;
        else if (k == "version") cur.version = v;
        else if (k == "source")  cur.source  = v;
        else if (k == "commit")  cur.commit  = v;
    }
    flush();
    return out;
}

static void write_lockfile(const fs::path& path,
                           const std::map<std::string, LockEntry>& entries) {
    std::ofstream out(path);
    out << "# quirk.lock — generated by `quirk pkg install`. Do not edit.\n"
        << "version = 1\n\n";
    // Stable order: sorted by name. std::map is already sorted.
    for (auto& kv : entries) {
        auto& e = kv.second;
        out << "[[package]]\n"
            << "name    = \"" << e.name    << "\"\n"
            << "version = \"" << e.version << "\"\n"
            << "source  = \"" << e.source  << "\"\n";
        if (!e.commit.empty())
            out << "commit  = \"" << e.commit << "\"\n";
        out << "\n";
    }
}

// ----------------------- Tag discovery & tarball install ---------------
// For GitHub URLs we can:
//   - List versions: `git ls-remote --tags <url>` (or GitHub API)
//   - Download a specific version's source as a tarball — no git clone,
//     no .git directory, no full history. Much faster.
// Non-GitHub URLs fall through to the existing git-clone path.

// Parse "github.com/owner/repo[.git]" out of an arbitrary spec URL.
// Returns "owner/repo" or empty string if it isn't a GitHub URL.
static std::string github_owner_repo(const std::string& url) {
    std::string s = url;
    auto p = s.find("://"); if (p != std::string::npos) s = s.substr(p + 3);
    // SSH form: git@github.com:owner/repo.git → strip prefix + replace ':'
    if (s.rfind("git@github.com:", 0) == 0) {
        s = "github.com/" + s.substr(15);
    }
    if (s.rfind("github.com/", 0) != 0) return "";
    s = s.substr(11);
    if (s.size() > 4 && s.substr(s.size() - 4) == ".git")
        s = s.substr(0, s.size() - 4);
    // Strip trailing slashes / fragments
    auto q = s.find_first_of(" \t?#");
    if (q != std::string::npos) s = s.substr(0, q);
    // Must look like owner/repo
    auto slash = s.find('/');
    if (slash == std::string::npos) return "";
    return s;
}

// Per-URL tag-list cache file. Sanitized owner-repo as filename.
static fs::path tags_cache_path(const std::string& ownerRepo) {
    fs::path c = cache_dir();
    if (c.empty()) return {};
    fs::path dir = c / "_tags";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::string fn = ownerRepo;
    for (char& ch : fn) if (ch == '/') ch = '-';
    return dir / (fn + ".tags");
}

// Run `git ls-remote --tags <url>` and return sorted tag names (semver-desc).
// Caches the result for 24h.
static std::vector<std::string> discover_tags(const std::string& gitUrl, bool forceRefresh = false) {
    std::vector<std::string> tags;
    std::string ownerRepo = github_owner_repo(gitUrl);
    if (ownerRepo.empty()) {
        // Non-GitHub: still works, just no separate cache file (use a sanitized URL)
        std::string sane = gitUrl;
        for (char& c : sane) if (c == '/' || c == ':') c = '-';
        ownerRepo = sane;
    }
    fs::path cache = tags_cache_path(ownerRepo);

    // Use cached list if fresh enough (24h). Simple `stat`-based check.
    if (!forceRefresh && !cache.empty() && fs::exists(cache)) {
        struct stat st;
        if (::stat(cache.string().c_str(), &st) == 0) {
            auto now = ::time(nullptr);
            if (now - st.st_mtime < 24 * 60 * 60) {
                std::ifstream in(cache);
                std::string line;
                while (std::getline(in, line)) {
                    if (!line.empty()) tags.push_back(line);
                }
                return tags;
            }
        }
    }

    // Run `git ls-remote --tags --refs <url>` and parse `<sha>\trefs/tags/<name>`.
    std::string url = gitUrl;
    if (url.find("://") == std::string::npos && url.rfind("git@", 0) != 0) {
        url = "https://" + url;
        if (url.size() < 4 || url.substr(url.size() - 4) != ".git") url += ".git";
    }
    std::string cmd = "git ls-remote --tags --refs \"" + url + "\" 2>/dev/null";
    FILE* p = qplat::popen_cmd(cmd.c_str(), "r");
    if (!p) return tags;
    char buf[1024];
    while (fgets(buf, sizeof(buf), p)) {
        std::string line(buf);
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string ref = line.substr(tab + 1);
        const std::string marker = "refs/tags/";
        auto m = ref.find(marker);
        if (m == std::string::npos) continue;
        std::string tag = ref.substr(m + marker.size());
        while (!tag.empty() && (tag.back() == '\n' || tag.back() == '\r')) tag.pop_back();
        if (!tag.empty()) tags.push_back(tag);
    }
    pclose(p);

    // Sort latest-first using version comparison (strip leading `v`).
    std::sort(tags.begin(), tags.end(), [](const std::string& a, const std::string& b) {
        auto strip = [](std::string s) { return (!s.empty() && s[0] == 'v') ? s.substr(1) : s; };
        return compare_versions(strip(a), strip(b)) > 0;
    });

    // Cache the result.
    if (!cache.empty()) {
        std::ofstream out(cache);
        for (auto& t : tags) out << t << "\n";
    }
    return tags;
}

// Try the GitHub codeload tarball for a single exact ref. Returns 0 on
// success. Wrapped by `download_github_tarball` which retries with/without
// the `v` prefix.
static int try_codeload_tarball(const std::string& ownerRepo, const std::string& ref,
                                const fs::path& target, bool quiet) {
    // codeload accepts both refs/tags/X and bare refs (resolves to tag or branch).
    std::string url = "https://codeload.github.com/" + ownerRepo + "/tar.gz/"
                    + (ref.empty() ? "HEAD" : ref);
    fs::path tmpTar = fs::temp_directory_path()
        / ("quirk_dl_" + std::to_string(getpid()) + ".tar.gz");
    fs::path extractDir = fs::temp_directory_path()
        / ("quirk_x_"  + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(extractDir, ec);
    fs::create_directories(extractDir, ec);

    // A 404 is normal when probing tag-name variants ("1.0.0" vs
    // "v1.0.0"), so failures stay silent; the caller decides what to
    // report. The caller printed the `Downloading` step: this adds the
    // bar / size. codeload builds tarballs on the fly, so no size up front.
    net::Result r = net::download(url, tmpTar, quiet ? "" : ownerRepo, -2, /*stepLine=*/false);
    if (!r.ok) {
        log::v(url + ": " + net::describe(r));
        return 1;
    }
    std::string tar = qplat::tar_cmd() + " -xzf \"" + tmpTar.string()
                    + "\" -C \"" + extractDir.string() + "\"";
    if (quiet) tar += " 2>/dev/null";
    if (qplat::run_shell(tar.c_str()) != 0) {
        fs::remove(tmpTar, ec);
        fs::remove_all(extractDir, ec);
        return 1;
    }

    // The tar contains a single `<repo>-<ref>/` directory. Move it to target.
    fs::path inner;
    for (auto& e : fs::directory_iterator(extractDir)) {
        if (e.is_directory()) { inner = e.path(); break; }
    }
    if (inner.empty()) {
        fs::remove(tmpTar, ec);
        fs::remove_all(extractDir, ec);
        return 1;
    }
    fs::remove_all(target, ec);
    fs::create_directories(target.parent_path(), ec);
    fs::rename(inner, target, ec);
    if (ec) {
        // Cross-device — copy + remove.
        fs::copy(inner, target,
                 fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        fs::remove_all(inner);
    }
    fs::remove(tmpTar, ec);
    fs::remove_all(extractDir, ec);
    return 0;
}

// Download a tarball, being lenient about the `v` prefix. Git-tag convention
// is `v1.0.0`, but users habitually type `1.0.0` in install commands (and
// some communities skip the prefix entirely). We try the user's input first,
// then the other form. On success, `actualRef` is set to whichever form
// worked (useful for messages).
static int download_github_tarball(const std::string& ownerRepo, const std::string& ref,
                                   const fs::path& target, bool quiet,
                                   std::string* actualRef = nullptr) {
    if (try_codeload_tarball(ownerRepo, ref, target, quiet) == 0) {
        if (actualRef) *actualRef = ref;
        return 0;
    }
    // Retry with the opposite v-prefix variant when the ref looks version-like.
    if (!ref.empty()) {
        std::string alt;
        if (std::isdigit((unsigned char)ref[0])) alt = "v" + ref;
        else if (ref[0] == 'v' && ref.size() > 1
                 && std::isdigit((unsigned char)ref[1])) alt = ref.substr(1);
        if (!alt.empty()
            && try_codeload_tarball(ownerRepo, alt, target, quiet) == 0) {
            if (actualRef) *actualRef = alt;
            return 0;
        }
    }
    return 1;
}

static fs::path cache_dir() {
    const char* h = qplat::home_env();
    if (!h) return {};
    fs::path c = fs::path(h) / ".quirk" / "cache";
    std::error_code ec;
    fs::create_directories(c, ec);
    return c;
}

static fs::path cache_entry(const std::string& name, const std::string& version) {
    fs::path c = cache_dir();
    if (c.empty()) return {};
    return c / (name + "-" + version);
}

// dist-info dir for an active install. Lives next to `<name>/` in packages/.
static fs::path dist_info_dir(const fs::path& pkgRoot, const std::string& name,
                              const std::string& version) {
    return pkgRoot / (name + "-" + version + ".dist-info");
}

// Locate the .dist-info for a name (matches `<name>-*.dist-info`). Returns
// the first match or an empty path. The active version is the unique sidecar.
static fs::path find_dist_info(const fs::path& pkgRoot, const std::string& name) {
    if (!fs::is_directory(pkgRoot)) return {};
    std::string prefix = name + "-";
    for (auto& e : fs::directory_iterator(pkgRoot)) {
        std::string fn = e.path().filename().string();
        if (fn.size() > prefix.size() + 10
            && fn.rfind(prefix, 0) == 0
            && fn.size() > 10
            && fn.substr(fn.size() - 10) == ".dist-info") {
            return e.path();
        }
    }
    return {};
}

// Read the active version of a package by inspecting its dist-info name.
// Returns "" if the package is not installed in `pkgRoot`.
static std::string read_current_version(const fs::path& pkgRoot, const std::string& name) {
    fs::path d = find_dist_info(pkgRoot, name);
    if (d.empty()) return "";
    std::string fn = d.filename().string();
    std::string prefix = name + "-";
    return fn.substr(prefix.size(), fn.size() - prefix.size() - 10); // strip prefix + .dist-info
}

// All cached versions of <name> as a sorted vector.
static std::vector<std::string> list_cached_versions(const std::string& name) {
    std::vector<std::string> out;
    fs::path c = cache_dir();
    if (c.empty() || !fs::is_directory(c)) return out;
    std::string prefix = name + "-";
    for (auto& e : fs::directory_iterator(c)) {
        std::string fn = e.path().filename().string();
        if (fn.rfind(prefix, 0) == 0 && (fs::is_directory(e.path()) || fs::is_symlink(e.path()))) {
            out.push_back(fn.substr(prefix.size()));
        }
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b){
        return compare_versions(a, b) < 0;
    });
    return out;
}

// Pick the highest cached version of <name> matching `range`. Empty string
// if no cached version matches.
static std::string pick_cached_version(const std::string& name, const std::string& range) {
    std::string best;
    for (auto& v : list_cached_versions(name)) {
        if (!version_satisfies(v, range)) continue;
        if (best.empty() || compare_versions(v, best) > 0) best = v;
    }
    return best;
}

// Write the metadata sidecar. `commit` is the cloned commit SHA (empty for
// non-git installs).
static void write_dist_info(const fs::path& pkgRoot, const Manifest& m, bool editable,
                            const std::string& commit = "") {
    fs::path d = dist_info_dir(pkgRoot, m.name, m.version);
    fs::create_directories(d);
    std::ofstream out(d / "METADATA");
    out << "Name: "      << m.name    << "\n"
        << "Version: "   << m.version << "\n";
    if (!m.description.empty())   out << "Summary: "        << m.description   << "\n";
    if (!m.author.empty())        out << "Author: "         << m.author        << "\n";
    if (!m.license.empty())       out << "License: "        << m.license       << "\n";
    if (!m.repository.empty())    out << "Repository: "     << m.repository    << "\n";
    if (!m.homepage.empty())      out << "Homepage: "       << m.homepage      << "\n";
    if (!m.quirk_version.empty()) out << "Requires-Quirk: " << m.quirk_version << "\n";
    if (!commit.empty())          out << "Commit: "         << commit          << "\n";
    out << "Installer: quirk\n";
    if (editable) out << "Editable: true\n";
    for (auto& dep : m.deps) out << "Requires: " << dep.first << " (" << dep.second << ")\n";
}

// Remove any existing dist-info sidecar(s) for <name> in pkgRoot. Used
// before writing a new one so we never end up with two sidecars.
static void clear_dist_info(const fs::path& pkgRoot, const std::string& name) {
    if (!fs::is_directory(pkgRoot)) return;
    std::string prefix = name + "-";
    std::vector<fs::path> toRemove;
    for (auto& e : fs::directory_iterator(pkgRoot)) {
        std::string fn = e.path().filename().string();
        if (fn.size() > prefix.size() + 10
            && fn.rfind(prefix, 0) == 0
            && fn.size() > 10
            && fn.substr(fn.size() - 10) == ".dist-info") {
            toRemove.push_back(e.path());
        }
    }
    for (auto& p : toRemove) fs::remove_all(p);
}

// Reject the install if the package declares a `quirk-version` constraint
// the running compiler doesn't satisfy. Empty constraint = no opinion.
static int check_quirk_version(const Manifest& m) {
    if (m.quirk_version.empty()) return 0;
    if (version_satisfies(QUIRK_VERSION, m.quirk_version)) return 0;
    std::cerr << "install: " << m.name << " requires quirk " << m.quirk_version
              << " (running " << QUIRK_VERSION << ")\n";
    return 1;
}

// Dev-only top-level entries we strip from installed packages. The cache
// keeps a faithful mirror; this filter only runs at install-into-packages/
// time. Editable installs aren't filtered (they're symlinks to source).
static bool is_dev_only_entry(const std::string& name) {
    return name == "tests" || name == "test" ||
           name == ".git"  || name == ".github" ||
           name == ".vscode" || name == ".idea";
}

// Copy <src> → <dst> recursively, skipping dev-only entries at the top level.
static std::error_code copy_pruned(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    fs::create_directories(dst, ec);
    if (ec) return ec;
    for (auto& e : fs::directory_iterator(src, ec)) {
        if (ec) return ec;
        std::string n = e.path().filename().string();
        if (is_dev_only_entry(n)) continue;
        fs::copy(e.path(), dst / n,
                 fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (ec) return ec;
    }
    return ec;
}

// Internal: replace packages/<name>/ with content from the cache entry.
//
// Atomicity: a copy that fails partway used to leave the user without their
// old version AND with a half-written new one. We now stage to a sibling
// `.<name>.__staging.<pid>/` and only swap into place once the copy
// completes. The window where `target` doesn't exist is now the single
// `rename(2)` call, not the duration of the copy.
//
// On crash mid-copy, leftover staging dirs are reclaimed by `remove_all` on
// the next install of the same package (we re-prep an empty staging path).
// What `quirk install` did with each package, for its per-package lines
// and the final summary — pip's "Using cached" / "Requirement already
// satisfied", plus `(via parent)` for a transitive dependency.
struct InstallTally {
    std::vector<std::string> installed;      // "name version", in install order
    int downloaded = 0, cached = 0, local = 0, satisfied = 0;
    std::string via;                         // parent of the package being installed
};
static InstallTally& install_tally() { static InstallTally t; return t; }
// Record one installed package and print its line.
static void report_installed(const std::string& name, const std::string& version,
                             const std::string& how, int InstallTally::*counter) {
    InstallTally& t = install_tally();
    t.*counter += 1;
    t.installed.push_back(name + " " + version);
    log::ok(name + " " + version + (how.empty() ? "" : log::dim(" (" + how + ")"))
            + (t.via.empty() ? "" : log::dim("  via " + t.via)));
}

static int materialize_from_cache(const fs::path& cachePath, const fs::path& pkgRoot,
                                  const Manifest& m, bool editable,
                                  const std::string& commit = "") {
    fs::path target  = pkgRoot / m.name;
    fs::path staging = pkgRoot / ("." + m.name + ".__staging." + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(staging, ec);   // clear any debris from a prior aborted run

    if (editable) {
        // Editable installs symlink the *source*, not the cache. No copy →
        // nothing to stage; just replace the target directly.
        if (fs::exists(target) || fs::is_symlink(target)) fs::remove_all(target);
        fs::create_directory_symlink(cachePath, target, ec);
#ifdef _WIN32
        if (ec) {
            // A symbolic link needs admin rights (or Developer Mode) on
            // Windows: "A required privilege is not held by the client". A
            // directory junction doesn't, and does the same here.
            std::error_code ec2;
            std::string abs = fs::absolute(cachePath, ec2).string();
            std::string cmd = "mklink /J \"" + target.string() + "\" \"" + abs + "\" >NUL";
            if (qplat::run_shell(cmd) == 0 && fs::exists(target, ec2)) ec.clear();
        }
#endif
        if (ec) {
            log::err("failed to install " + target.string() + ": " + ec.message());
            return 1;
        }
    } else {
        // "src layout" flatten: a package whose repo has `src/index.quirk`
        // (the convention we generate when splitting stdlib packages — and
        // what pip/npm-style packagings produce) installs the *contents*
        // of `src/` directly into `<pkgRoot>/<name>/`. Without this,
        // relative imports like `from ...sys` walk through the extra
        // `src/` segment and land one level shallow vs the flat layout
        // they were written against. README / LICENSE / quirk.toml stay
        // at the top of the cache and aren't part of the runtime
        // package, so they don't need to be copied.
        fs::path copyFrom = cachePath;
        for (const auto& entry : quirk_src::variants((cachePath / "src" / "index").string()))
            if (fs::exists(entry)) { copyFrom = cachePath / "src"; break; }
        // Copy into staging first; the old target stays intact while we work.
        ec = copy_pruned(copyFrom, staging);
        if (ec) {
            log::err("failed to stage " + m.name + ": " + ec.message());
            fs::remove_all(staging);
            return 1;
        }
        // Atomic swap: only at this single instant is `target` gone.
        if (fs::exists(target) || fs::is_symlink(target)) fs::remove_all(target);
        fs::rename(staging, target, ec);
        if (ec) {
            log::err("failed to swap " + m.name + " into place: " + ec.message());
            fs::remove_all(staging);
            return 1;
        }
    }
    clear_dist_info(pkgRoot, m.name);
    write_dist_info(pkgRoot, m, editable, commit);
    return 0;
}

static int install_local(const std::string& path_spec, bool editable,
                         const std::string& pinVersion = "",
                         LockEntry* outLock = nullptr) {
    fs::path src = path_spec;
    if (!path_spec.empty() && path_spec[0] == '~') {
        const char* home = qplat::home_env();
        if (home) src = fs::path(home) / path_spec.substr(path_spec.size() > 1 && path_spec[1] == '/' ? 2 : 1);
    }
    std::error_code ec;
    src = fs::absolute(src, ec);
    if (ec || !fs::is_directory(src)) {
        log::err("'" + path_spec + "' is not a directory");
        return 1;
    }
    Manifest m;
    if (!read_manifest((src / "quirk.toml").string(), m) || m.name.empty()) {
        log::err("no quirk.toml (or missing `name =`) in " + src.string());
        return 1;
    }
    if (m.version.empty()) m.version = "0.0.0";
    if (check_quirk_version(m) != 0) return 1;

    fs::path pkgRoot = package_install_dir();
    fs::create_directories(pkgRoot);

    // Fast-path: a pin matches something we already have cached. No re-fetch,
    // just materialize from the cache. Editable always re-symlinks from source.
    if (!pinVersion.empty() && !editable) {
        std::string cached = pick_cached_version(m.name, pinVersion);
        if (!cached.empty()) {
            Manifest mCached;
            fs::path entry = cache_entry(m.name, cached);
            if (entry.empty() || !read_manifest((entry / "quirk.toml").string(), mCached)) {
                mCached.name = m.name; mCached.version = cached;
            }
            log::v("cache hit: " + entry.string());
            if (materialize_from_cache(entry, pkgRoot, mCached, false) != 0) return 1;
            report_installed(m.name, cached, "from cache", &InstallTally::cached);
            if (outLock) *outLock = {m.name, cached, path_spec, ""};
            return 0;
        }
    }

    if (!pinVersion.empty() && !version_satisfies(m.version, pinVersion)) {
        log::err("requested " + m.name + "@" + pinVersion
                 + " but source declares version " + m.version);
        return 1;
    }

    // Populate the cache for this (name, version) if missing. Editable skips
    // the cache (it'd be a symlink to the source — pointless to cache).
    if (!editable) {
        fs::path entry = cache_entry(m.name, m.version);
        if (!entry.empty() && !fs::exists(entry)) {
            fs::create_directories(entry.parent_path());
            log::v("caching " + src.string() + " → " + entry.string());
            fs::copy(src, entry,
                     fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            if (ec) {
                log::err("failed to cache " + src.string() + " → " + entry.string()
                         + ": " + ec.message());
                fs::remove_all(entry);
                return 1;
            }
            fs::remove_all(entry / ".git");
        } else {
            log::v("cache already has " + m.name + "-" + m.version);
        }
        if (materialize_from_cache(entry, pkgRoot, m, false) != 0) return 1;
        report_installed(m.name, m.version, "snapshot from " + src.string(), &InstallTally::local);
    } else {
        if (materialize_from_cache(src, pkgRoot, m, true) != 0) return 1;
        report_installed(m.name, m.version, "editable from " + src.string(), &InstallTally::local);
    }
    if (outLock) *outLock = {m.name, m.version, path_spec, ""};
    return 0;
}

static int install_one(const std::string& spec_str, bool quiet, bool editable = false,
                       LockEntry* outLock = nullptr) {
    // Split off `@<version>` from a local path or bare-name spec (git URLs
    // are handled by parse_spec below). A leading `~/`, `./`, or `/` marks a
    // path; otherwise we'll see if it's a bare package name below.
    std::string pathPart = spec_str;
    std::string pinVersion;
    bool isPathLike = !spec_str.empty()
        && (spec_str[0] == '/' || spec_str[0] == '~' || spec_str[0] == '.');
    bool looksLikeGitSpec = spec_str.find("://") != std::string::npos
                         || spec_str.find('/') != std::string::npos;
    if (isPathLike || !looksLikeGitSpec) {
        auto at = spec_str.find('@');
        if (at != std::string::npos) {
            pathPart = spec_str.substr(0, at);
            pinVersion = spec_str.substr(at + 1);
        }
    }
    if (is_local_path(pathPart)) return install_local(pathPart, editable, pinVersion, outLock);

    // Bare-name install: `quirk install <name>[@<range>]`.
    // Two-step resolution:
    //   1. If a pin is given AND we have a matching cached version, switch
    //      (instant; same as before — no network).
    //   2. Otherwise, look the name up via aliases / registry and recurse
    //      with the resolved URL spec.
    if (!isPathLike && !looksLikeGitSpec) {
        // Stdlib short-circuit: when running inside a venv, every stdlib
        // package is already exposed via a symlink at
        // <venv>/lib/quirk/stdlib/<name> → ~/.quirk/packages/<name>.
        // That symlink tracks `quirk compiler update` automatically.
        // Materialising a real copy under <venv>/lib/quirk/packages/
        // creates a frozen snapshot that *shadows* the symlink in
        // resolver order (packages/ wins over stdlib/), so users
        // silently keep using a stale version even after the global
        // has been refreshed. Refuse the install when no pin is given;
        // a pinned version is an explicit deviation and is honored.
        // Python-strict (2.2.11+): refuse to install stdlib names into
        // site-packages, full stop. The stdlib lives at
        // <venv>/lib/quirk/stdlib/<name> as a symlink that tracks
        // `quirk compiler update`; installing a same-named copy would
        // be a structural anti-pattern (and was the silent shadowing
        // bug we fixed in 2.2.8 with short-circuit-+-cleanup logic).
        // No more lockfile dance, no special-case for pinned versions:
        // if you need to override a stdlib package, vendor it under a
        // different name. Defensive sweep below catches legacy installs
        // a user might have lying around in the *old* packages/ dir.
        if (is_active_venv()) {
            const auto& stdlib = stdlib_registry();
            if (stdlib.count(pathPart)) {
                const char* envHome = std::getenv("QUIRK_HOME");
                if (envHome) {
                    fs::path symlink = fs::path(envHome) / "lib" / "quirk" /
                                       "stdlib" / pathPart;
                    std::error_code ec;
                    // Best-effort cleanup of any pre-2.2.11 frozen copy
                    // that's still lurking in the old packages/ dir.
                    for (const char* dir : {"packages", "site-packages"}) {
                        fs::path stale = fs::path(envHome) / "lib" / "quirk" /
                                         dir / pathPart;
                        if (fs::exists(stale, ec)) fs::remove_all(stale, ec);
                    }
                    log::err(pathPart + " is part of the stdlib");
                    std::cerr << "    " << log::dim(
                        "stdlib packages are exposed at " + symlink.string() +
                        " and tracked by `quirk compiler update`") << "\n";
                    std::cerr << "    " << log::dim(
                        "to use a different version, vendor it under a new "
                        "name (`quirk pkg install github.com/you/" + pathPart +
                        "-fork`)") << "\n";
                    return 1;
                }
            }
        }

        if (!pinVersion.empty()) {
            std::string chosen = pick_cached_version(pathPart, pinVersion);
            if (!chosen.empty()) {
                fs::path entry = cache_entry(pathPart, chosen);
                Manifest m;
                if (!read_manifest((entry / "quirk.toml").string(), m)) {
                    m.name = pathPart; m.version = chosen;
                }
                fs::path pkgRoot = package_install_dir();
                fs::create_directories(pkgRoot);
                log::v("cache hit: " + entry.string());
                if (materialize_from_cache(entry, pkgRoot, m, false) != 0) return 1;
                report_installed(pathPart, chosen, "from cache", &InstallTally::cached);
                if (outLock) *outLock = {pathPart, chosen, spec_str, ""};
                return 0;
            }
        }
        // Try the registry / aliases.
        log::v("registry lookup: " + pathPart);
        std::string resolved = registry_lookup(pathPart);
        if (resolved.empty()) {
            // Fresh machine (no registry-cache.toml yet) or a stale index:
            // fetch it once and retry, like `quirk show` does.
            refresh_registry_index(true);
            resolved = registry_lookup(pathPart);
        }
        if (!resolved.empty()) {
            log::v("resolved → " + resolved);
            // User pin > registry default pin. Strip any `@…` already on the
            // resolved URL and replace it with the user's pin if they gave one.
            std::string full = resolved;
            if (!pinVersion.empty()) {
                auto at = full.find('@');
                if (at != std::string::npos) full = full.substr(0, at);
                full += "@" + pinVersion;
            }
            int rc = install_one(full, quiet, editable, outLock);
            // Preserve the original short-name spec in the lock entry.
            if (rc == 0 && outLock) outLock->source = spec_str;
            return rc;
        }
        if (!pinVersion.empty()) {
            log::err(pathPart + " not in registry or cache");
            std::cerr << "    " << log::dim("hint: `quirk pkg cache list " + pathPart
                                            + "` shows what's cached") << "\n";
            std::cerr << "    " << log::dim("hint: `quirk pkg registry add " + pathPart
                                            + " <url>` registers a name") << "\n";
            return 1;
        }
        log::err(pathPart + " is not a known package");
        std::cerr << "    " << log::dim("hint: `quirk pkg registry add " + pathPart
                                        + " github.com/owner/repo`") << "\n";
        std::cerr << "    " << log::dim("hint: or `quirk pkg install github.com/owner/repo`") << "\n";
        return 1;
    }

    PkgSpec spec = parse_spec(spec_str);
    fs::path pkgRoot = package_install_dir();
    fs::create_directories(pkgRoot);

    // If the user gave a range/version spec but no explicit ref, resolve
    // against the published tags (so `slug@'>=0.1,<1.0'` picks the highest
    // matching tag without us having to clone).
    std::string ownerRepo = github_owner_repo(spec.url);
    if (!ownerRepo.empty()
        && !spec.ref.empty()
        && spec.ref.find_first_of("=<>!,") != std::string::npos) {
        log::step("Resolving", spec.name + log::dim("  " + spec.ref + "  → tag listing"));
        std::vector<std::string> tags = discover_tags(spec.url);
        log::v(std::to_string(tags.size()) + " tag(s) discovered for " + spec.url);
        std::string best;
        for (auto& t : tags) {
            std::string stripped = (!t.empty() && t[0] == 'v') ? t.substr(1) : t;
            if (!version_satisfies(stripped, spec.ref)) continue;
            if (best.empty()
                || compare_versions(stripped[0]=='v'?stripped.substr(1):stripped,
                                    best[0]=='v'?best.substr(1):best) > 0) {
                best = t;
            }
        }
        if (best.empty()) {
            log::err(std::string("no tag of ") + spec.url + " satisfies '" + spec.ref + "'");
            std::cerr << "    " << log::dim("available:");
            for (size_t i = 0; i < tags.size() && i < 8; i++)
                std::cerr << " " << tags[i];
            if (tags.size() > 8) std::cerr << " …";
            std::cerr << "\n";
            return 1;
        }
        log::v("selected " + best + " (highest matching tag)");
        spec.ref = best;
    }

    // Tarball-first download for GitHub URLs (faster, no git required at
    // runtime, no .git dir to strip). Falls back to `git clone` otherwise.
    fs::path tmp = fs::temp_directory_path()
        / ("quirk_dl_" + spec.name + "_" + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);

    log::step("Downloading",
              spec.name + (spec.ref.empty() ? "" : " " + spec.ref)
              + log::dim("  " + spec.url));

    bool usedTarball = false;
    if (!ownerRepo.empty()) {
        std::string actual;
        if (download_github_tarball(ownerRepo, spec.ref, tmp, quiet, &actual) == 0) {
            usedTarball = true;
            spec.ref = actual;     // canonicalize for the success message
            log::v("tarball: codeload.github.com/" + ownerRepo + "/tar.gz/" + actual);
        } else if (!spec.ref.empty()) {
            log::err(std::string("tarball download failed (does tag/branch '")
                     + spec.ref + "' exist?)");
            std::cerr << "    " << log::dim("hint: `quirk pkg versions " + ownerRepo
                                            + "` shows what's published") << "\n";
            return 1;
        }
        // If no ref and tarball failed, fall through to git clone.
    }
    if (!usedTarball) {
        log::v("falling back to `git clone` for " + spec.url);
        auto run_clone = [&](const std::string& ref) -> int {
            std::string cmd = "git -c advice.detachedHead=false clone --quiet --depth 1";
            if (!ref.empty()) cmd += " --branch \"" + ref + "\"";
            cmd += " \"" + spec.url + "\" \"" + tmp.string() + "\"";
            cmd += " 2>/dev/null";
            return qplat::run_shell(cmd.c_str());
        };
        int rc = run_clone(spec.ref);
        if (rc != 0 && !spec.ref.empty()) {
            std::error_code ec; fs::remove_all(tmp, ec);
            // Retry with the opposite v-prefix variant for version-like refs.
            std::string alt;
            if (std::isdigit((unsigned char)spec.ref[0])) alt = "v" + spec.ref;
            else if (spec.ref[0] == 'v' && spec.ref.size() > 1
                     && std::isdigit((unsigned char)spec.ref[1])) alt = spec.ref.substr(1);
            if (!alt.empty() && run_clone(alt) == 0) {
                spec.ref = alt;
                rc = 0;
            }
        }
        if (rc != 0) {
            log::err("failed to clone " + spec.name);
            fs::remove_all(tmp);
            return rc;
        }
    }
    Manifest m;
    if (!read_manifest((tmp / "quirk.toml").string(), m) || m.name.empty()) {
        log::err(spec.name + ": cloned repo has no quirk.toml (or missing `name =`)");
        fs::remove_all(tmp);
        return 1;
    }
    if (m.version.empty()) m.version = "0.0.0";
    if (check_quirk_version(m) != 0) { fs::remove_all(tmp); return 1; }

    // Capture the commit SHA before stripping `.git/` (tarball downloads
    // don't have a .git, so commit stays empty for those).
    std::string commit = usedTarball ? "" : git_head(tmp);
    fs::remove_all(tmp / ".git");

    // Populate cache for (name, version) if missing; otherwise drop the
    // fresh clone and use what we already cached.
    fs::path entry = cache_entry(m.name, m.version);
    if (entry.empty()) {
        std::cerr << "install: cannot determine cache directory (HOME unset?)\n";
        fs::remove_all(tmp);
        return 1;
    }
    if (!fs::exists(entry)) {
        fs::create_directories(entry.parent_path());
        log::v("caching to " + entry.string());
        fs::rename(tmp, entry, ec);
        if (ec) {
            // rename failed (likely cross-device); fall back to copy.
            fs::copy(tmp, entry,
                     fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            fs::remove_all(tmp);
            if (ec) {
                log::err("failed to cache " + spec.name + ": " + ec.message());
                return 1;
            }
        }
    } else {
        log::v("cache already has " + m.name + "-" + m.version);
        fs::remove_all(tmp);
    }

    log::v("materializing into " + (pkgRoot / m.name).string());
    if (materialize_from_cache(entry, pkgRoot, m, false, commit) != 0) return 1;
    report_installed(m.name, m.version, commit.empty() ? "" : commit.substr(0, 7),
                     &InstallTally::downloaded);
    if (outLock) *outLock = {m.name, m.version, spec_str, commit};
    return 0;
}

// Does an installed `version` satisfy the @<pin> appended to a spec?
// Used for transitive conflict checks — we cheap-compare a new constraint
// against an already-resolved version without re-installing.
static bool pin_matches_version(const std::string& pin, const std::string& version) {
    if (pin.empty()) return true;
    if (pin.find_first_of("=<>!,") != std::string::npos)
        return version_satisfies(version, pin);
    // Literal version-or-tag (v1.0.0 vs 1.0.0): strip the `v`.
    std::string p = (!pin.empty() && pin[0] == 'v') ? pin.substr(1) : pin;
    std::string v = (!version.empty() && version[0] == 'v') ? version.substr(1) : version;
    return p == v;
}

// Pull the `@<pin>` part off the *end* of a spec (after the last `@` that
// isn't part of `://` or `git@`). Returns empty if there's no pin.
static std::string pin_of_spec(const std::string& spec) {
    if (spec.empty()) return "";
    // Skip a possible ssh-style `git@host:path` prefix.
    size_t startAt = 0;
    if (spec.compare(0, 4, "git@") == 0) startAt = 4;
    // Skip past `scheme://`.
    auto scheme = spec.find("://", startAt);
    if (scheme != std::string::npos) startAt = scheme + 3;
    auto at = spec.find('@', startAt);
    if (at == std::string::npos) return "";
    return spec.substr(at + 1);
}

static int cmd_install(const std::vector<std::string>& args) {
    // ---- Argument parsing ------------------------------------------------
    // Recognized flags: -r/--read <file>, -e/--editable <path>, --dev,
    // --frozen, --no-lock. Anything else is a positional package spec.
    std::string manifestFile;
    std::vector<std::string> specs;
    std::set<std::string> editableSpecs;
    bool includeDevDeps = false;
    bool frozen = false;
    bool noLock = false;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "-r" || args[i] == "--read") {
            if (i + 1 >= args.size()) { std::cerr << "install: -r requires a filename\n"; return 1; }
            manifestFile = args[++i];
        } else if (args[i] == "-e" || args[i] == "--editable") {
            if (i + 1 >= args.size()) { std::cerr << "install: -e requires a local path\n"; return 1; }
            const std::string& p = args[++i];
            specs.push_back(p);
            editableSpecs.insert(p);
        } else if (args[i] == "--dev")    includeDevDeps = true;
        else if (args[i] == "--frozen")   frozen = true;
        else if (args[i] == "--no-lock")  noLock = true;
        else                              specs.push_back(args[i]);
    }
    if (specs.empty() && manifestFile.empty()) manifestFile = "quirk.toml";

    fs::path lockPath = fs::path(manifestFile.empty() ? "quirk.toml" : manifestFile)
                            .parent_path() / "quirk.lock";
    auto lock         = read_lockfile(lockPath);
    auto originalLock = lock;
    bool hadLockfile  = !lock.empty() || fs::exists(lockPath);

    // ---- BFS resolver state ----------------------------------------------
    // `processed[name] = (version, source-spec-used)` for every package
    // we've finished installing in this run. Used for (a) dedup — each name
    // is installed exactly once, and (b) conflict detection — if a later
    // queued spec pins a version the already-installed one doesn't match.
    std::map<std::string, std::pair<std::string, std::string>> processed;
    struct Pending { std::string spec; std::string via; bool editable; };
    std::vector<Pending> queue;
    auto enqueue = [&](const std::string& s, const std::string& via, bool ed) {
        queue.push_back({s, via, ed});
    };

    // Materialize one queued spec. Sets processed/lock on success; queues
    // the installed package's manifest [deps] for further processing.
    // The lockfile keys by the package's actual `name` (from its
    // quirk.toml), not by the URL basename. `preview_name(spec)` for a
    // git spec returns the URL basename — `quirk-crypto` for
    // `github.com/.../quirk-crypto`. Without an alias, --frozen and the
    // pinned-install fast-path would miss a lockfile entry whose name
    // is `crypto`. Build a URL → lockfile-name map once so we can look
    // up either way.
    auto urlKey = [](const std::string& src) {
        std::string s = src;
        auto at = s.find('@');
        if (at != std::string::npos) s = s.substr(0, at);
        if (s.size() >= 4 && s.substr(s.size() - 4) == ".git") s = s.substr(0, s.size() - 4);
        if (s.rfind("https://", 0) == 0) s = s.substr(8);
        if (s.rfind("http://", 0) == 0)  s = s.substr(7);
        return s;
    };
    std::map<std::string, std::string> lockByUrl;
    for (auto& kv : lock) lockByUrl[urlKey(kv.second.source)] = kv.first;

    // The installed name each spec on the command line produced. It's what
    // `quirk.toml` must record: a package's own name (`prompt`) often
    // differs from its repo name (`quirk-prompt`), which preview_name sees.
    std::map<std::string, std::string> nameOfSpec;

    // Returns 0 on success, 1 on failure, 2 if skipped (already processed).
    auto install_pending = [&](const Pending& p) -> int {
        install_tally().via = p.via;
        auto done = [&](const LockEntry& e, const std::string& spec, const fs::path& pkgDir) {
            processed[e.name] = {e.version, spec};
            lock[e.name] = e;
            if (p.via.empty()) nameOfSpec[p.spec] = e.name;
            // Queue its own [deps]. The installed dir holds only the
            // package's sources (a `src/` layout drops quirk.toml), so the
            // manifest comes from the cache entry, or the source dir for a
            // local / editable install. Reading only `pkgDir` silently
            // skipped every transitive dependency.
            std::string localSrc = e.source.substr(0, e.source.find('@'));
            for (const fs::path& mf : {pkgDir / "quirk.toml",
                                       cache_entry(e.name, e.version) / "quirk.toml",
                                       is_local_path(localSrc) ? fs::absolute(localSrc) / "quirk.toml"
                                                               : fs::path()}) {
                Manifest m;
                if (mf.empty() || !read_manifest(mf.string(), m)) continue;
                // A dependency given as a relative path ("../syntax") is the
                // package's: relative to its own source folder (a local
                // one) or its manifest's — not to where `quirk install` runs.
                fs::path base = is_local_path(localSrc) ? fs::absolute(localSrc) : mf.parent_path();
                for (auto& dep : m.deps) {
                    std::string spec = dep.second;
                    if (!spec.empty() && spec[0] == '.') spec = (base / spec).lexically_normal().string();
                    enqueue(spec, e.name, false);
                }
                break;
            }
        };
        std::string name = preview_name(p.spec);

        // If preview_name returned the URL basename but the lockfile
        // keys by manifest name, the URL fallback maps spec → real
        // name. Used by both the dedup check and --frozen.
        if (!lock.count(name)) {
            auto urlMatch = lockByUrl.find(urlKey(p.spec));
            if (urlMatch != lockByUrl.end()) name = urlMatch->second;
        }

        // (a) Dedup + conflict: have we already resolved this name?
        if (!name.empty()) {
            auto it = processed.find(name);
            if (it != processed.end()) {
                std::string pin = pin_of_spec(p.spec);
                if (!pin.empty() && !pin_matches_version(pin, it->second.first)) {
                    log::err("conflicting constraint on " + name
                             + ": " + it->second.first + " (already selected)"
                             + " doesn't satisfy '" + pin + "'"
                             + (p.via.empty() ? "" : " " + log::dim("(via " + p.via + ")")));
                    return 1;
                }
                return 2;  // already done, no work to do
            }
        }

        // (b) --frozen: every package must be present in the lockfile.
        if (frozen && !name.empty() && !lock.count(name)) {
            log::err("--frozen: '" + name + "' not in quirk.lock"
                     + (p.via.empty() ? "" : log::dim(" (via " + p.via + ")")));
            return 1;
        }

        // (c) Lockfile fast-path: if we know `name` and it's locked, install
        // at the pinned version. This is what makes `--frozen` reproducible
        // and gives the rest of the run a stable target.
        if (!name.empty() && lock.count(name)) {
            const LockEntry& le = lock[name];
            std::string src = le.source;
            auto at = src.find('@');
            if (at != std::string::npos) src = src.substr(0, at);
            std::string pin = le.commit.empty() ? le.version : le.commit;
            std::string lockedSpec = src + "@" + pin;
            if (!p.editable && !le.version.empty()) {
                // Already installed at the locked version: nothing to do
                // (pip's "Requirement already satisfied").
                fs::path have = package_install_dir() / le.name;
                if (fs::is_directory(have) && read_current_version(package_install_dir(), le.name) == le.version) {
                    InstallTally& t = install_tally();
                    t.satisfied++;
                    t.installed.push_back(le.name + " " + le.version);
                    log::ok(le.name + " " + le.version + log::dim(" (already installed)")
                            + (p.via.empty() ? "" : log::dim("  via " + p.via)));
                    done(le, lockedSpec, have);
                    return 0;
                }
                // In the cache at the locked version: no download.
                fs::path entry = cache_entry(le.name, le.version);
                Manifest cm;
                if (!entry.empty() && read_manifest((entry / "quirk.toml").string(), cm)) {
                    fs::create_directories(package_install_dir());
                    if (materialize_from_cache(entry, package_install_dir(), cm, false, le.commit) == 0) {
                        report_installed(le.name, le.version, "from cache", &InstallTally::cached);
                        done(le, lockedSpec, package_install_dir() / le.name);
                        return 0;
                    }
                }
            }
            LockEntry e;
            if (install_one(lockedSpec, false, p.editable, &e) == 0) {
                done(e, lockedSpec, package_install_dir() / e.name);
                return 0;
            }
            if (frozen) {
                log::err("--frozen: failed to install " + name + " at locked pin " + pin);
                return 1;
            }
            log::warn(name + ": locked version no longer installable, re-resolving");
        }

        // (d) Fresh install (no lock, or lock fast-path fell through).
        LockEntry e;
        int rc = install_one(p.spec, false, p.editable, &e);
        if (rc != 0) return 1;
        // An empty `e.name` means install_one short-circuited without
        // doing real work (e.g. the stdlib short-circuit in a venv).
        // Don't record an empty lock entry — it'd write a malformed
        // `[[package]] name = ""` and on the next run route through the
        // lockfile fast-path with an empty version → "pkg@" spec.
        if (e.name.empty()) return 0;
        done(e, p.spec, package_install_dir() / e.name);
        return 0;
    };

    // ---- Seed the queue --------------------------------------------------
    install_tally() = InstallTally{};
    auto t0 = std::chrono::steady_clock::now();
    size_t directCount = 0;
    if (!manifestFile.empty()) {
        Manifest m;
        if (!read_manifest(manifestFile, m)) {
            log::err("cannot read manifest '" + manifestFile + "'");
            return 1;
        }
        size_t total = m.deps.size() + (includeDevDeps ? m.dev_deps.size() : 0);
        if (total == 0) {
            std::string msg = "no dependencies declared in " + manifestFile;
            if (!includeDevDeps && !m.dev_deps.empty())
                msg += " (use --dev to include " + std::to_string(m.dev_deps.size()) + " dev-deps)";
            log::note(msg);
            return 0;
        }
        if (frozen && !hadLockfile) {
            log::err("--frozen requires an existing quirk.lock");
            return 1;
        }
        log::step("Installing", std::to_string(total) + " package(s) "
                  + log::dim("from " + manifestFile));
        for (auto& d : m.deps)     { enqueue(d.second, "", false); directCount++; }
        if (includeDevDeps) for (auto& d : m.dev_deps) { enqueue(d.second, "", false); directCount++; }
    }
    for (auto& s : specs) { enqueue(s, "", editableSpecs.count(s) > 0); directCount++; }

    // ---- Drain the queue (BFS-ish; insertion order doesn't matter much) --
    size_t okCount = 0, failCount = 0;
    while (!queue.empty()) {
        Pending p = queue.back(); queue.pop_back();
        int rc = install_pending(p);
        if      (rc == 0) okCount++;
        else if (rc == 1) failCount++;
        // rc == 2 = silently dedup'd; don't tally
    }

    // ---- Project manifest: append newly-installed positional specs -------
    Manifest projMan;
    bool haveManifest = fs::exists("quirk.toml") && read_manifest("quirk.toml", projMan);
    if (haveManifest) {
        bool dirty = false;
        for (auto& s : specs) {
            auto real = nameOfSpec.find(s);
            std::string name = real != nameOfSpec.end() ? real->second : preview_name(s);
            if (name.empty() || !processed.count(name)) continue;
            std::string stored;
            if (is_local_path(s)) {
                std::error_code ec;
                fs::path abs = fs::absolute(s, ec);
                stored = ec ? s : abs.string();
            } else {
                stored = s;
            }
            bool found = false;
            for (auto& d : projMan.deps)
                if (d.first == name) { d.second = stored; found = true; break; }
            if (!found) projMan.deps.emplace_back(name, stored);
            dirty = true;
        }
        if (dirty) write_manifest("quirk.toml", projMan);
    }

    // ---- Lockfile --------------------------------------------------------
    if (!noLock && !lock.empty() && lock != originalLock) {
        write_lockfile(lockPath, lock);
        log::v("wrote " + lockPath.string() + " (" + std::to_string(lock.size()) + " entries)");
    }

    // ---- Summary --------------------------------------------------------
    if (!log::quiet_flag() && (okCount + failCount) > 0) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        std::string elapsed = ms < 1000
            ? std::to_string(ms) + "ms"
            : std::to_string(ms / 1000) + "." + std::to_string((ms / 100) % 10) + "s";
        // pip-style: what's installed now, then how each one got there.
        const InstallTally& t = install_tally();
        std::string names;
        for (size_t i = 0; i < t.installed.size(); i++) names += (i ? ", " : "") + t.installed[i];
        std::vector<std::string> how;
        if (t.downloaded) how.push_back(std::to_string(t.downloaded) + " downloaded");
        if (t.cached)     how.push_back(std::to_string(t.cached) + " from cache");
        if (t.local)      how.push_back(std::to_string(t.local) + " local");
        if (t.satisfied)  how.push_back(std::to_string(t.satisfied) + " already installed");
        size_t transitive = okCount > directCount ? okCount - directCount : 0;
        if (transitive)   how.push_back(std::to_string(transitive) + " transitive");
        if (failCount)    how.push_back(std::to_string(failCount) + " failed");
        std::string detail;
        for (size_t i = 0; i < how.size(); i++) detail += (i ? ", " : "") + how[i];
        log::step("Finished", (names.empty() ? std::string("nothing installed") : names)
                  + log::dim("  (" + detail + ") in " + elapsed));
    }
    return failCount > 0 ? 1 : 0;
}

// `quirk sync` — one-command bootstrap for a fresh `git clone`. Creates a
// `.venv/` if missing, installs every dep declared by `quirk.toml` (frozen
// against `quirk.lock` when one exists), and prints the activation hint.
//
// Re-running is idempotent: existing venv is reused, lock entries that
// already match what's installed are no-ops.
static int cmd_sync(const std::vector<std::string>& args) {
    bool noVenv = false;
    bool includeDevDeps = false;
    for (auto& a : args) {
        if (a == "--no-venv")               noVenv = true;
        else if (a == "--dev")              includeDevDeps = true;
        else if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk sync [--no-venv] [--dev]\n"
                "    Bootstrap a Quirk project for a fresh clone:\n"
                "      1. create ./.venv (unless --no-venv)\n"
                "      2. install every dep from quirk.toml at locked versions\n"
                "      3. print the `source .venv/bin/activate` hint\n"
                "    --no-venv   install into ./packages/ instead of a venv\n"
                "    --dev       also install [dev-deps] (CI / contributors)\n";
            return 0;
        }
        else { log::err("sync: unknown flag '" + a + "'"); return 1; }
    }

    if (!fs::exists("quirk.toml")) {
        log::err("no quirk.toml here — nothing to sync");
        std::cerr << "    " << log::dim("(cd into your project root, or run `quirk new <name>`)") << "\n";
        return 1;
    }

    // Pick the venv. If one is already activated, respect it. Otherwise
    // default to ./.venv (which we create on demand).
    fs::path venvDir;
    bool alreadyActive = false;
    bool createdVenv  = false;
    if (is_active_venv()) {
        venvDir = std::getenv("QUIRK_HOME");
        alreadyActive = true;
    } else if (!noVenv) {
        venvDir = fs::absolute(".venv");
        if (!fs::exists(venvDir)) {
            log::step("Creating", "venv at " + log::dim(".venv/"));
            if (build_venv(venvDir, /*repair=*/false) != 0) return 1;
            createdVenv = true;
        } else {
            log::v("reusing existing .venv");
        }
    }

    // Temporarily point QUIRK_HOME at the venv so `package_install_dir()`
    // routes the install into it. The user hasn't activated yet (and may
    // not — they could just want sync to do the work), but the install
    // should still land in the venv.
    std::string savedHome;
    bool hadSavedHome = false;
    if (!venvDir.empty() && !alreadyActive) {
        if (const char* h = std::getenv("QUIRK_HOME")) { savedHome = h; hadSavedHome = true; }
        setenv("QUIRK_HOME", venvDir.string().c_str(), 1);
    }

    bool hasLock = fs::exists("quirk.lock");
    std::vector<std::string> installArgs;
    if (hasLock) installArgs.push_back("--frozen");
    if (includeDevDeps) installArgs.push_back("--dev");
    int rc = cmd_install(installArgs);

    // Restore the prior env exactly.
    if (!venvDir.empty() && !alreadyActive) {
        if (hadSavedHome) setenv("QUIRK_HOME", savedHome.c_str(), 1);
        else              unsetenv("QUIRK_HOME");
    }

    if (rc != 0) return rc;

    // Final hint. Skip when the user is already activated (they don't need it).
    if (!alreadyActive && !venvDir.empty()) {
        std::string label = createdVenv ? "Activate the venv with:"
                                        : "To use the venv, run:";
        std::cout << "\n" << label << "\n"
                  << "    " << log::bold(activate_hint(fs::relative(venvDir).string())) << "\n";
    }
    return 0;
}

static int cmd_remove(const std::vector<std::string>& names) {
    if (names.empty()) {
        std::cerr << "remove: need at least one package name\n";
        return 1;
    }
    Manifest projMan;
    bool haveManifest = fs::exists("quirk.toml") && read_manifest("quirk.toml", projMan);
    // Also keep the lockfile honest. Without this, `pkg remove logger` left
    // a stale `[[package]]` entry behind, so a subsequent `pkg install
    // --frozen` would either resurrect the package or fail with a confusing
    // "lockfile/manifest mismatch". Lockfile is only loaded when one exists
    // — bare removes outside a project (no quirk.toml) skip this step.
    fs::path lockPath = "quirk.lock";
    bool haveLockfile = fs::exists(lockPath);
    std::map<std::string, LockEntry> lockEntries =
        haveLockfile ? read_lockfile(lockPath) : std::map<std::string, LockEntry>{};
    bool lockChanged = false;
    fs::path pkgRoot = package_install_dir();
    for (auto& nv : names) {
        // <name>@<version> drops only that cached version; bare name uninstalls
        // the active code + dist-info (cache untouched — use `quirk cache clean`).
        std::string n = nv, ver;
        auto at = nv.find('@');
        if (at != std::string::npos) { n = nv.substr(0, at); ver = nv.substr(at + 1); }

        if (ver.empty()) {
            fs::path code = pkgRoot / n;
            bool hadCode = fs::exists(code) || fs::is_symlink(code);
            log::v("removing " + code.string());
            fs::remove_all(code);
            clear_dist_info(pkgRoot, n);
            if (hadCode || !find_dist_info(pkgRoot, n).empty()) {
                log::ok("removed " + n);
                if (haveManifest) {
                    auto it = projMan.deps.begin();
                    while (it != projMan.deps.end()) {
                        if (it->first == n) it = projMan.deps.erase(it);
                        else                 ++it;
                    }
                }
                if (lockEntries.erase(n) > 0) lockChanged = true;
            } else {
                log::warn(n + " not installed");
            }
            continue;
        }

        // Drop one cached version. Doesn't touch the active install unless
        // that's the version being removed.
        fs::path entry = cache_entry(n, ver);
        if (!fs::exists(entry)) {
            log::warn(n + "@" + ver + " not cached");
        } else {
            log::v("removing " + entry.string());
            fs::remove_all(entry);
            log::ok("removed cache: " + n + "@" + ver);
        }
        // If this was the active version, drop the active install too.
        if (read_current_version(pkgRoot, n) == ver) {
            fs::remove_all(pkgRoot / n);
            clear_dist_info(pkgRoot, n);
            log::note(log::dim("(was active; uninstalled)"));
            if (lockEntries.erase(n) > 0) lockChanged = true;
        }
    }
    if (haveManifest) write_manifest("quirk.toml", projMan);
    if (lockChanged) {
        if (lockEntries.empty()) {
            // Don't leave a header-only lockfile behind — confusing for git
            // diffs and for new contributors. If we removed everything,
            // remove the file itself.
            std::error_code ec;
            fs::remove(lockPath, ec);
        } else {
            write_lockfile(lockPath, lockEntries);
        }
    }
    return 0;
}

static int cmd_upgrade(const std::vector<std::string>& names) {
    Manifest projMan;
    if (!read_manifest("quirk.toml", projMan)) {
        std::cerr << "upgrade: no quirk.toml in this directory\n";
        return 1;
    }
    auto picked = [&](const std::string& n) {
        if (names.empty()) return true;
        for (auto& x : names) if (x == n) return true;
        return false;
    };
    fs::path pkgRoot = package_install_dir();
    for (auto& d : projMan.deps) {
        if (!picked(d.first)) continue;
        log::step("Upgrading", d.first);

        // Local install: pick the highest cached version and materialize it.
        bool isLocal = !d.second.empty()
            && (d.second[0] == '/' || d.second[0] == '~' || d.second[0] == '.');
        if (isLocal) {
            std::string best = pick_cached_version(d.first, "");
            std::string active = read_current_version(pkgRoot, d.first);
            if (best.empty()) {
                log::warn(d.first + " not cached");
                continue;
            }
            if (best == active) {
                log::note(d.first + log::dim(" already at " + best));
                continue;
            }
            fs::path entry = cache_entry(d.first, best);
            Manifest mC;
            if (!read_manifest((entry / "quirk.toml").string(), mC)) {
                mC.name = d.first; mC.version = best;
            }
            if (materialize_from_cache(entry, pkgRoot, mC, false) != 0) continue;
            log::ok(d.first + " " + active + log::dim(" → ") + best);
            continue;
        }

        // Git URL: re-clone at the default branch's HEAD (existing behavior).
        fs::path p = pkgRoot / d.first;
        if (fs::exists(p)) fs::remove_all(p);
        std::string spec = d.second;
        auto at = spec.find('@');
        if (at != std::string::npos) spec = spec.substr(0, at);
        install_one(spec, false);
    }
    return 0;
}

static int cmd_list() {
    fs::path pkgDir = package_install_dir();
    if (!fs::exists(pkgDir) || !fs::is_directory(pkgDir)) {
        std::cout << "No packages installed (no " << pkgDir.string() << "/ directory).\n";
        return 0;
    }
    struct Row { std::string name, version; std::vector<std::string> cached; };
    std::vector<Row> rows;
    for (auto& entry : fs::directory_iterator(pkgDir)) {
        std::string fn = entry.path().filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        // Skip dist-info dirs; we use them as the index instead.
        if (fn.size() > 10 && fn.substr(fn.size() - 10) == ".dist-info") continue;
        if (!fs::is_directory(entry.path()) && !fs::is_symlink(entry.path())) continue;
        Row r;
        r.name    = fn;
        r.version = read_current_version(pkgDir, fn);
        if (r.version.empty()) {
            // Fallback: read manifest directly (handles installs without dist-info)
            Manifest m;
            if (read_manifest((entry.path() / "quirk.toml").string(), m) && !m.version.empty())
                r.version = m.version;
            else r.version = "?";
        }
        r.cached = list_cached_versions(fn);
        rows.push_back(std::move(r));
    }
    if (rows.empty()) {
        std::cout << "No packages installed.\n";
        return 0;
    }
    size_t pad = 0;
    for (auto& r : rows) if (r.name.size() > pad) pad = r.name.size();
    std::cout << log::bold(std::to_string(rows.size()) + " package(s) installed") << ":\n";
    for (auto& r : rows) {
        std::cout << "  " << r.name;
        for (size_t i = r.name.size(); i < pad + 2; i++) std::cout << ' ';
        std::cout << log::GREEN() << r.version << log::RESET();
        if (r.cached.size() > 1) {
            std::ostringstream extras;
            extras << "  (cached: ";
            bool first = true;
            for (auto& v : r.cached) {
                if (v == r.version) continue;
                if (!first) extras << ", ";
                extras << v; first = false;
            }
            extras << ")";
            std::cout << log::dim(extras.str());
        }
        std::cout << "\n";
    }
    return 0;
}

// ----------------------- Package discovery (search / show) --------------
// The registry index is only `name = "url"` lines, so descriptions and
// versions come from each package's own quirk.toml on its default branch
// (raw.githubusercontent.com/<owner>/<repo>/HEAD/<file>). Fetched files
// are cached for 24h under ~/.quirk/cache/_meta/<owner>-<repo>/; a file
// the repo doesn't have leaves a `<file>.missing` marker so it isn't
// asked for again until the cache expires.

static int stdout_cols() {
    int c = qplat::stdout_cols(100);
    return c > 40 ? c : 100;
}

static bool file_younger_than(const fs::path& p, long secs) {
    struct stat st;
    if (::stat(p.string().c_str(), &st) != 0) return false;
    return ::time(nullptr) - st.st_mtime < secs;
}

static constexpr long DISCOVERY_TTL = 24 * 60 * 60;

// Re-download the registry index when it's missing, older than a day, or
// `force`. Silent; a failed fetch keeps whatever copy is already cached.
static void refresh_registry_index(bool force) {
    fs::path cache = registry_cache_path();
    if (!force && file_younger_than(cache, DISCOVERY_TTL)) return;
    fs::path tmp = cache.string() + ".tmp";
    if (net::download(resolve_registry_url(), tmp).ok) {
        std::error_code ec;
        fs::rename(tmp, cache, ec);
    }
}

// Fetch `file` from the default branch of every repo in `urls` (GitHub
// only), up to 8 at once. Returns the local path per URL, empty when the
// repo has no such file or couldn't be reached.
static std::vector<fs::path> fetch_repo_files(const std::vector<std::string>& urls,
                                              const std::string& file, bool refresh) {
    std::vector<fs::path> out(urls.size());
    std::vector<net::Item> items;
    std::vector<size_t> idx;
    fs::path base = cache_dir() / "_meta";
    for (size_t i = 0; i < urls.size(); i++) {
        std::string ownerRepo = github_owner_repo(urls[i]);
        if (ownerRepo.empty()) continue;
        std::string dirName = ownerRepo;
        for (char& c : dirName) if (c == '/') c = '-';
        fs::path dir = base / dirName;
        fs::path f = dir / file, missing = dir / (file + ".missing");
        if (!refresh && file_younger_than(f, DISCOVERY_TTL)) { out[i] = f; continue; }
        if (!refresh && file_younger_than(missing, DISCOVERY_TTL)) continue;
        std::error_code ec;
        fs::create_directories(dir, ec);
        items.push_back({"https://raw.githubusercontent.com/" + ownerRepo + "/HEAD/" + file,
                         dir / (file + ".tmp"), "", -2});
        idx.push_back(i);
    }
    if (items.empty()) return out;
    auto res = net::download_many(items, false);
    for (size_t k = 0; k < items.size(); k++) {
        fs::path dir = items[k].out.parent_path();
        fs::path f = dir / file, missing = dir / (file + ".missing");
        std::error_code ec;
        if (res[k].ok) {
            fs::rename(items[k].out, f, ec);
            fs::remove(missing, ec);
            out[idx[k]] = f;
        } else if (res[k].http == 404) {
            fs::remove(f, ec);
            std::ofstream(missing.string()).put('\n');
        } else if (fs::exists(f)) {
            out[idx[k]] = f;                      // offline: keep the stale copy
        }
    }
    return out;
}

static std::string lowercase(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// First `width` display columns of `s` (UTF-8 aware), with "…" when cut.
static std::string clip_cols(const std::string& s, int width) {
    if (width <= 1) return "";
    int cols = 0;
    for (unsigned char ch : s) cols += (ch & 0xC0) != 0x80;
    if (cols <= width) return s;
    std::string out;
    int c = 0;
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char ch = (unsigned char)s[i];
        if ((ch & 0xC0) != 0x80) { if (c == width - 1) break; c++; }
        out += s[i];
    }
    return out + "…";
}

// `quirk search [<term>...] [--refresh]`: every registry, stdlib and
// local-alias package whose name or description contains all the terms
// (case-insensitive). No terms lists everything.
static int cmd_search(const std::vector<std::string>& args) {
    bool refresh = false;
    std::vector<std::string> terms;
    for (auto& a : args) {
        if (a == "--refresh") refresh = true;
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "search: unknown option '" << a << "'\n";
            return 1;
        } else terms.push_back(lowercase(a));
    }
    refresh_registry_index(refresh);

    struct Entry { std::string name, url, source; };
    std::map<std::string, Entry> all;             // sorted by name
    for (auto& kv : stdlib_registry()) all[kv.first] = {kv.first, kv.second, "stdlib"};
    for (auto& kv : read_kv_file(registry_cache_path()))
        if (!all.count(kv.first)) all[kv.first] = {kv.first, kv.second, ""};
    // An alias wins the URL (as `install` resolves it), but a published
    // package keeps its stdlib / registry label.
    for (auto& kv : read_kv_file(aliases_path())) {
        auto it = all.find(kv.first);
        if (it == all.end()) all[kv.first] = {kv.first, kv.second, "alias"};
        else it->second.url = kv.second;
    }

    std::vector<Entry> entries;
    std::vector<std::string> urls;
    for (auto& kv : all) {
        std::string u = kv.second.url;
        auto at = u.find('@');
        if (at != std::string::npos) u = u.substr(0, at);
        entries.push_back(kv.second);
        urls.push_back(u);
    }
    const bool tty = ::isatty(STDERR_FILENO) && !log::quiet_flag();
    if (tty) std::cerr << log::dim("Fetching package info…") << std::flush;
    auto files = fetch_repo_files(urls, "quirk.toml", refresh);
    if (tty) std::cerr << "\r\x1b[2K" << std::flush;

    struct Row { std::string name, version, desc, source; };
    std::vector<Row> rows;
    for (size_t i = 0; i < entries.size(); i++) {
        Manifest m;
        if (!files[i].empty()) read_manifest(files[i].string(), m);
        std::string hay = lowercase(entries[i].name + " " + m.description);
        bool match = true;
        for (auto& t : terms) if (hay.find(t) == std::string::npos) { match = false; break; }
        if (!match) continue;
        rows.push_back({entries[i].name, files[i].empty() ? "?" : m.version,
                        m.description, entries[i].source});
    }
    // An exact name match goes first.
    if (terms.size() == 1)
        std::stable_partition(rows.begin(), rows.end(),
                              [&](const Row& r) { return lowercase(r.name) == terms[0]; });
    if (rows.empty()) {
        std::cout << "No packages match";
        for (auto& t : terms) std::cout << " '" << t << "'";
        std::cout << ".\n";
        return 1;
    }
    size_t nameW = 0, verW = 0;
    for (auto& r : rows) { nameW = std::max(nameW, r.name.size()); verW = std::max(verW, r.version.size()); }
    const int cols = stdout_cols();
    for (auto& r : rows) {
        std::string tag = r.source.empty() ? "" : " (" + r.source + ")";
        int room = cols - 2 - (int)nameW - 2 - (int)verW - 2 - (int)tag.size();
        std::cout << "  " << log::bold(r.name) << std::string(nameW - r.name.size() + 2, ' ')
                  << log::GREEN() << r.version << log::RESET()
                  << std::string(verW - r.version.size() + 2, ' ')
                  << clip_cols(r.desc, room) << log::dim(tag) << "\n";
    }
    return 0;
}

// Print README text: all of it with `full`, else the first 30 lines and a
// pointer to the rest.
static void print_readme(const fs::path& readme, const std::string& pkg, bool full) {
    std::ifstream in(readme);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    while (!lines.empty() && trim(lines.back()).empty()) lines.pop_back();
    if (lines.empty()) return;
    const size_t cap = 30;
    size_t n = full ? lines.size() : std::min(lines.size(), cap);
    std::cout << "\n";
    for (size_t i = 0; i < n; i++) std::cout << "  " << lines[i] << "\n";
    if (n < lines.size())
        std::cout << "  " << log::dim("… " + std::to_string(lines.size() - n)
                                      + " more lines (quirk show " + pkg + " --readme)") << "\n";
}

static int cmd_show(const std::vector<std::string>& argsIn) {
    bool refresh = false, readmeOnly = false, noReadme = false;
    std::vector<std::string> args;
    for (auto& a : argsIn) {
        if (a == "--refresh") refresh = true;
        else if (a == "--readme") readmeOnly = true;
        else if (a == "--no-readme") noReadme = true;
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "show: unknown option '" << a << "'\n";
            return 1;
        } else args.push_back(a);
    }
    if (args.empty()) {
        std::cerr << "show: need a package name\n";
        return 1;
    }
    auto kv = [](const std::string& k, const std::string& v) {
        std::cout << log::dim(k + std::string(13 - k.size(), ' ')) << v << "\n";
    };
    auto strip = [](std::string u) {
        auto at = u.find('@');
        return at == std::string::npos ? u : u.substr(0, at);
    };

    // What to describe: `<name>` (registry / aliases / stdlib, or just
    // installed) or a repo URL.
    const std::string spec = args[0];
    const bool isUrl = spec.find('/') != std::string::npos;
    fs::path pkgRoot = package_install_dir();
    std::string name = isUrl ? spec.substr(spec.find_last_of('/') + 1) : spec;
    std::string url;
    Manifest m;
    bool haveManifest = false;
    if (!isUrl && fs::exists(pkgRoot / name / "quirk.toml"))    // legacy installs kept it
        haveManifest = read_manifest((pkgRoot / name / "quirk.toml").string(), m);
    if (isUrl) url = strip(spec);
    else if (haveManifest && !m.repository.empty()) url = strip(m.repository);
    else {
        url = strip(registry_lookup(name));
        if (url.empty() && !fs::exists(pkgRoot / name)) {
            refresh_registry_index(true);
            url = strip(registry_lookup(name));
        }
    }
    if (url.empty() && !fs::exists(pkgRoot / name)) {
        log::err("show: '" + spec + "' isn't installed or in the registry");
        std::cerr << "    " << log::dim("try `quirk search " + spec + "`") << "\n";
        return 1;
    }
    if (!haveManifest && !url.empty()) {
        auto f = fetch_repo_files({url}, "quirk.toml", refresh);
        haveManifest = !f[0].empty() && read_manifest(f[0].string(), m);
        if (isUrl && haveManifest && !m.name.empty()) name = m.name;
    }

    fs::path readme;
    if (fs::exists(pkgRoot / name / "README.md")) readme = pkgRoot / name / "README.md";
    else if ((readmeOnly || !noReadme) && !url.empty())
        readme = fetch_repo_files({url}, "README.md", refresh)[0];
    if (readmeOnly) {
        if (readme.empty()) { std::cerr << name << ": no README.md\n"; return 1; }
        print_readme(readme, name, true);
        return 0;
    }

    const bool installed = fs::exists(pkgRoot / name);
    std::string current = installed ? read_current_version(pkgRoot, name) : "";
    if (current.empty() && installed && haveManifest && fs::exists(pkgRoot / name / "quirk.toml"))
        current = m.version;
    std::string latest;
    if (!url.empty()) {
        auto tags = discover_tags(url, refresh);
        if (!tags.empty()) latest = (tags[0][0] == 'v') ? tags[0].substr(1) : tags[0];
    }

    kv("name:", log::bold(haveManifest && !m.name.empty() ? m.name : name));
    if (!current.empty()) kv("version:", std::string(log::GREEN()) + current + log::RESET());
    if (!latest.empty()) {
        if (!current.empty() && compare_versions(latest, current) > 0)
            kv("latest:", std::string(log::YELLOW()) + latest + log::RESET()
                          + log::dim("  (quirk upgrade " + name + ")"));
        else if (current.empty())
            kv("latest:", std::string(log::GREEN()) + latest + log::RESET());
        else
            kv("latest:", latest);
    } else if (current.empty() && haveManifest) {
        kv("version:", m.version + log::dim("  (untagged)"));
    }
    if (haveManifest) {
        if (!m.description.empty())   kv("description:", m.description);
        if (!m.author.empty())        kv("author:",      m.author);
        if (!m.license.empty())       kv("license:",     m.license);
        if (!m.quirk_version.empty()) kv("requires:",    "quirk " + m.quirk_version);
        if (!m.homepage.empty())      kv("homepage:",    m.homepage);
    }
    if (!url.empty()) kv("source:", url);
    if (installed) {
        fs::path di = find_dist_info(pkgRoot, name);
        std::string commit;
        if (!di.empty()) {
            std::ifstream meta(di / "METADATA");
            std::string line;
            while (std::getline(meta, line))
                if (line.rfind("Commit: ", 0) == 0) { commit = line.substr(8); break; }
        }
        if (!commit.empty()) kv("commit:", commit);
        kv("installed:", "yes" + log::dim("  (" + (pkgRoot / name).string() + ")"));
    } else {
        kv("installed:", "no" + log::dim("  (quirk install " + (isUrl ? spec : name) + ")"));
    }
    if (haveManifest && !m.deps.empty()) {
        std::cout << log::dim("deps:") << "\n";
        for (auto& d : m.deps) std::cout << "  " << d.first << " = " << d.second << "\n";
    }
    auto cached = list_cached_versions(name);
    if (cached.size() > 1) {
        std::cout << log::dim("cached versions: ");
        for (size_t i = 0; i < cached.size(); i++) {
            if (i) std::cout << ", ";
            std::cout << cached[i];
            if (cached[i] == current) std::cout << " " << log::GREEN() << "(active)" << log::RESET();
        }
        std::cout << "\n";
    }
    if (!readme.empty()) print_readme(readme, name, false);
    return 0;
}

// Absolute path to the running quirk binary — used when we need to re-invoke
// ourselves (eval, module, check). Linux + macOS today; Windows is the next
// portability hop.
//
//   Linux:  /proc/self/exe is a symlink to the running image; readlink it.
//   macOS:  _NSGetExecutablePath returns the path the loader used. It can
//           contain `..` or symlinks, so we realpath() it for a canonical
//           form. Falls back to argv[0]-ish "quirk" on either if the
//           syscall fails for any reason.
static std::string self_binary() {
#if defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) {
        char resolved[4096];
        if (realpath(buf, resolved)) return resolved;
        return buf;
    }
    return "quirk";
#elif defined(_WIN32)
    return qplat::self_exe();
#else
    // Linux (and WSL, which is Linux): /proc/self/exe.
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = '\0'; return buf; }
    return "quirk";
#endif
}

// ---- Package validation -----------------------------------------------
// Pre-flight checks before registering. Returns the number of errors found
// (warnings don't count). All findings are printed to stdout/stderr with
// a status glyph: ✓ pass, ⚠ warn, ✗ error.

struct CheckFinding {
    enum Level { OK, WARN, ERROR } level;
    std::string message;
    std::string hint;
};

// Run shell command, capture stdout. Returns trimmed output.
static std::string capture(const std::string& cmd) {
    FILE* p = qplat::popen_cmd((cmd + " 2>/dev/null").c_str(), "r");
    if (!p) return "";
    char buf[1024]; std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    pclose(p);
    return trim(out);
}

// Forward-decls: defined alongside `cmd_auth` further down. Used by
// the release-push chain and the update-check cache I/O.
std::string quirk_load_github_token();
std::string quirk_json_str(const std::string& body, const std::string& key);
// Forward-decl: defined later. `quirk compiler stdlib` delegates here.
static int cmd_stdlib(const std::vector<std::string>& args);

static bool valid_pkg_name(const std::string& n) {
    if (n.empty()) return false;
    for (char c : n) {
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_')) return false;
    }
    return true;
}

// Run all package checks on the current directory's package. Reads files
// directly so it works regardless of whether the package is installed.
static std::vector<CheckFinding> validate_package(const Manifest& m) {
    std::vector<CheckFinding> out;
    auto add = [&](CheckFinding::Level lvl, std::string msg, std::string hint = "") {
        out.push_back({lvl, std::move(msg), std::move(hint)});
    };

    // --- Manifest fields ------------------------------------------------
    if (m.name.empty())         add(CheckFinding::ERROR, "manifest is missing `name`");
    else if (!valid_pkg_name(m.name))
        add(CheckFinding::ERROR, "name '" + m.name + "' has invalid characters",
            "use only [a-zA-Z0-9_-]");
    else add(CheckFinding::OK, "name = \"" + m.name + "\"");

    if (m.version.empty())      add(CheckFinding::ERROR, "manifest is missing `version`");
    else                         add(CheckFinding::OK, "version = \"" + m.version + "\"");

    if (m.repository.empty())   add(CheckFinding::ERROR, "manifest is missing `repository`",
                                     "add `repository = \"github.com/<owner>/<repo>\"`");
    else                         add(CheckFinding::OK, "repository = \"" + m.repository + "\"");

    if (m.description.empty())  add(CheckFinding::WARN, "no `description` set",
                                     "users see this in `quirk pkg show`");
    if (m.license.empty())      add(CheckFinding::WARN, "no `license` set",
                                     "common choices: MIT, Apache-2.0, BSD-3-Clause");
    if (m.quirk_version.empty())
        add(CheckFinding::WARN, "no `quirk-version` constraint",
            "add `quirk-version = \">=0.2.0\"` to guard against compiler-version drift");

    // --- Entry point ----------------------------------------------------
    std::string entryRel = m.entry;
    if (entryRel.empty()) {
        entryRel = "src/index" + quirk_src::preferred();
        for (const auto& v : quirk_src::variants("src/index"))
            if (fs::exists(v)) { entryRel = v; break; }
    }
    fs::path entry = entryRel;
    if (!fs::exists(entry))
        add(CheckFinding::ERROR, "entry point not found: " + entryRel,
            m.entry.empty() ? "create src/index.qk or set `entry = ...`" : "");
    else add(CheckFinding::OK, "entry point: " + entryRel);

    // --- tests/ directory -----------------------------------------------
    if (!fs::is_directory("tests"))
        add(CheckFinding::WARN, "no tests/ directory",
            "even one tests/sanity_test.qk catches regressions");

    // --- .gitignore -----------------------------------------------------
    {
        std::ifstream gi(".gitignore");
        std::string line; bool packagesIgnored = false;
        while (gi && std::getline(gi, line)) {
            std::string t = trim(line);
            if (t == "packages/" || t == "packages" || t == "/packages") {
                packagesIgnored = true; break;
            }
        }
        if (!gi)
            add(CheckFinding::WARN, ".gitignore missing",
                "add one ignoring packages/ and .venv/");
        else if (!packagesIgnored)
            add(CheckFinding::WARN, ".gitignore doesn't exclude `packages/`",
                "consumers' installed deps would otherwise get committed");
    }

    // --- Git state ------------------------------------------------------
    if (fs::is_directory(".git")) {
        std::string status = capture("git status --porcelain");
        if (!status.empty())
            add(CheckFinding::WARN, "working tree is dirty",
                "commit or stash before tagging a release");

        std::string remote = capture("git remote get-url origin");
        if (!remote.empty() && !m.repository.empty()) {
            // Normalize both sides for comparison
            auto norm = [](std::string s) {
                auto p = s.find("://"); if (p != std::string::npos) s = s.substr(p + 3);
                if (s.rfind("git@", 0) == 0) {
                    auto colon = s.find(':');
                    if (colon != std::string::npos) s = s.substr(4) /* drop git@ */, s.replace(s.find(':'), 1, "/");
                }
                if (s.size() > 4 && s.substr(s.size() - 4) == ".git") s.resize(s.size() - 4);
                return s;
            };
            if (norm(remote) != norm(m.repository))
                add(CheckFinding::WARN, "git remote 'origin' (" + remote
                    + ") differs from manifest `repository`",
                    "either fix the manifest or update the remote");
        }

        std::string tags = capture("git tag --sort=-v:refname");
        if (tags.empty())
            add(CheckFinding::WARN, "no git tags",
                "tag a release: `git tag v" + m.version + " && git push --tags`");
        else {
            std::string latest = tags.substr(0, tags.find('\n'));
            std::string stripped = latest;
            if (!stripped.empty() && stripped[0] == 'v') stripped = stripped.substr(1);
            if (stripped != m.version)
                add(CheckFinding::WARN, "latest git tag (" + latest
                    + ") doesn't match manifest version (" + m.version + ")",
                    "tag a release: `git tag v" + m.version + " && git push --tags`");
        }
    } else {
        add(CheckFinding::WARN, "not a git repo",
            "run `git init` so users can install via URL");
    }

    // --- Compile check on the entry --------------------------------------
    if (fs::exists(entry)) {
        std::string cmd = "\"" + self_binary() + "\" --check \"" + entry.string() + "\" 2>&1";
        FILE* p = qplat::popen_cmd(cmd.c_str(), "r");
        std::string output;
        char buf[2048];
        while (p && fgets(buf, sizeof(buf), p)) output += buf;
        int rc = p ? pclose(p) : -1;
        if (rc == 0) add(CheckFinding::OK, "type-check passed (" + entryRel + ")");
        else {
            std::string firstLine = output.substr(0, output.find('\n'));
            add(CheckFinding::ERROR, "type-check failed",
                firstLine.empty() ? "" : "first error: " + firstLine);
        }
    }
    return out;
}

// Print findings in a uniform way, return error count.
static int print_findings(const std::vector<CheckFinding>& fs) {
    int errors = 0, warns = 0, oks = 0;
    for (auto& f : fs) {
        const char* glyph = f.level == CheckFinding::ERROR ? "✗"
                          : f.level == CheckFinding::WARN  ? "⚠" : "✓";
        std::ostream& out = (f.level == CheckFinding::ERROR) ? std::cerr : std::cout;
        out << "  " << glyph << " " << f.message << "\n";
        if (!f.hint.empty()) out << "      → " << f.hint << "\n";
        if (f.level == CheckFinding::ERROR) errors++;
        else if (f.level == CheckFinding::WARN) warns++;
        else oks++;
    }
    std::cout << "\n  " << oks << " ok, " << warns << " warning(s), "
              << errors << " error(s)\n";
    return errors;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk fmt` — code formatter. Mirrors the VS Code FormatterProvider so the
// CLI and the editor produce identical output. Operates line-by-line with
// awareness of:
//   • brace depth → indentation (4 spaces / level)
//   • string literals → preserved verbatim
//   • `//` comments → preserved verbatim
//   • `---` docstring blocks → contents untouched, only re-indented
// And applies operator/separator spacing rules to non-string, non-comment
// regions. The formatter is safe by design — it doesn't reorder, wrap, or
// re-bracket; it only fixes whitespace.
// ─────────────────────────────────────────────────────────────────────────

// Apply the per-token spacing rules to a chunk of code (already stripped
// of string literals and trailing comments). Used by fmt_one_line.
static std::string fmt_apply_spacing(std::string text) {
    static const std::regex reComma     (R"(,\s*)");
    // Multi-char operators must come BEFORE the single-char ones so they
    // win the alternation: compound assigns (`+=`, `-=`, `*=`, `/=`, `%=`)
    // before `+`/`-`/`*`/`/`/`%`; `->` before `-`; `==`/`!=`/`<=`/`>=`
    // before single-char comparison operators. Without these, `i += 1`
    // becomes `i + = 1` — a syntax error.
    static const std::regex reOps       (R"(\s*(:=|\+=|-=|\*=|/=|%=|->|==|!=|<=|>=|\+|-|\*|/)\s*)");
    static const std::regex reColon     (R"(:(?!=)\s*)");
    // Don't insert space inside an empty `{}` (Map literal). The lookahead
    // `(?!\s*\})` only matches `{` when something other than `}` follows.
    static const std::regex reBrace     (R"(\s*\{(?!\s*\})\s*)");
    static const std::regex reDoubleSpc (R"( +)");
    // Unary-minus fixup: when ` - <digit>` follows an operator, `(`, `[`,
    // or `,`, the `-` is the sign of a numeric literal — drop the space
    // between `-` and the digit. So `x = - 5` → `x = -5`, `foo(-1, -2)`
    // stays unmangled. Binary uses (`a - b`) aren't touched because their
    // left context is a word character, not an operator.
    static const std::regex reUnaryMinus(
        R"(([\(\[,=+\-*/%<>!]|:=|->|==|!=|<=|>=) - (\d))");
    // After unary fixup, `( -5` becomes `( -5`. Collapse the leftover space
    // after `(`/`[` so we get `(-5)` / `[-1, -2]` — canonical form.
    static const std::regex reOpenUnary(R"(([\(\[]) -(\d))");
    text = std::regex_replace(text, reComma,  ", ");
    text = std::regex_replace(text, reOps,    " $1 ");
    text = std::regex_replace(text, reColon,  ": ");
    text = std::regex_replace(text, reBrace,  " { ");
    text = std::regex_replace(text, reDoubleSpc, " ");
    text = std::regex_replace(text, reUnaryMinus, "$1 -$2");
    text = std::regex_replace(text, reOpenUnary,  "$1-$2");
    // Paren padding fixup: collapse any leading space after `(` or
    // `[` (`f(   x, y)` → `f(x, y)`) and any trailing space before
    // `)` or `]` (`f(x, y   )` → `f(x, y)`). Ran after the general
    // spacing rules so the earlier operator/colon passes don't
    // leave stray padding around call boundaries.
    static const std::regex reOpenPad (R"(([\(\[]) +)");
    static const std::regex reClosePad(R"( +([\)\]]))");
    text = std::regex_replace(text, reOpenPad,  "$1");
    text = std::regex_replace(text, reClosePad, "$1");
    // Deliberately *don't* trim trailing whitespace here. This function is
    // called whenever we flush a code segment, including right before a
    // string literal — e.g. `: ` flushed before `"Alice"` must keep its
    // trailing space, otherwise `{ "name": "Alice" }` becomes `..":"Alice".
    // Whole-line trimming happens in fmt_source (top of the per-line loop).
    return text;
}

// Format the spacing of a single line. Walks character-by-character so we
// can identify string literals and comments without touching them; spacing
// rules run only on the "code" segments between strings/comments.
static std::string fmt_one_line(const std::string& line) {
    std::string out;
    std::string buffer;
    bool inString = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        // Toggle string state on unescaped `"`.
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) {
            if (!inString) {
                out += fmt_apply_spacing(buffer);
                buffer.clear();
                inString = true;
                out += '"';
                continue;
            } else {
                out += buffer + '"';
                buffer.clear();
                inString = false;
                continue;
            }
        }
        if (inString) {
            buffer += c;
        } else {
            // Stop formatting at a line comment — emit it verbatim.
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
                out += fmt_apply_spacing(buffer);
                if (!out.empty() && out.back() != ' ') out += ' ';
                out += line.substr(i);
                buffer.clear();
                return out;
            }
            buffer += c;
        }
    }
    if (!buffer.empty()) out += inString ? buffer : fmt_apply_spacing(buffer);
    // Final whole-line trim: the ` { ` spacing rule appends a trailing space
    // when `{` ends a line (block opening). Strip leading/trailing whitespace
    // on the assembled formatted line; indentation is reapplied by the caller.
    size_t s = 0, e = out.size();
    while (s < e && (out[s] == ' ' || out[s] == '\t')) s++;
    while (e > s && (out[e - 1] == ' ' || out[e - 1] == '\t')) e--;
    return out.substr(s, e - s);
}

// Net brace-depth change for this line — `+1` per `{`/`[` outside a string
// or comment, `-1` per `}`/`]`. Used to track indentation for the NEXT line.
static int fmt_indent_delta(const std::string& line) {
    int change = 0;
    bool inString = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (!inString && c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) { inString = !inString; continue; }
        if (inString) continue;
        if (c == '{' || c == '[') change++;
        else if (c == '}' || c == ']') change--;
    }
    return change;
}

// Reformat an entire source string. Returns the canonical form.
static std::string fmt_source(const std::string& src) {
    std::vector<std::string> lines;
    {
        std::string cur;
        for (char c : src) {
            if (c == '\n') { lines.push_back(std::move(cur)); cur.clear(); }
            else if (c != '\r') cur += c;
        }
        if (!cur.empty()) lines.push_back(std::move(cur));
    }

    int indent = 0;
    bool inDocBlock = false;
    std::string out;
    out.reserve(src.size());

    for (auto& raw : lines) {
        // Trim trailing whitespace before any analysis.
        std::string line = raw;
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();

        // Trimmed view for keyword detection.
        size_t s = 0;
        while (s < line.size() && (line[s] == ' ' || line[s] == '\t')) s++;
        std::string trimmed = line.substr(s);

        if (trimmed.empty()) { out += '\n'; continue; }

        // Toggle docstring block state on bare `---`.
        if (trimmed == "---") {
            inDocBlock = !inDocBlock;
            for (int k = 0; k < indent * 4; k++) out += ' ';
            out += "---\n";
            continue;
        }

        // Inline single-line docstring `--- text ---` — preserve the whole
        // line verbatim modulo indentation. Otherwise the `-` operator-
        // spacing rule would mangle the leading/trailing `---` into ` - - -`.
        // Requires `length >= 7` so we don't match `------` lines (still a
        // bare separator) and the start/end markers can't overlap.
        if (trimmed.size() >= 7
            && trimmed.compare(0, 3, "---") == 0
            && trimmed.compare(trimmed.size() - 3, 3, "---") == 0) {
            for (int k = 0; k < indent * 4; k++) out += ' ';
            out += trimmed;
            out += '\n';
            continue;
        }

        // Inside a docstring: preserve the line verbatim modulo trailing
        // whitespace (already trimmed). Don't re-indent docstring content.
        if (inDocBlock) { out += line; out += '\n'; continue; }

        // Lines opening with `}`/`]`/`else`/`elif` dedent themselves first.
        int currentIndent = indent;
        if (!trimmed.empty()
            && (trimmed[0] == '}' || trimmed[0] == ']'
                || trimmed.rfind("else", 0) == 0
                || trimmed.rfind("elif", 0) == 0))
            currentIndent = std::max(0, currentIndent - 1);

        std::string formatted = fmt_one_line(trimmed);

        for (int k = 0; k < currentIndent * 4; k++) out += ' ';
        out += formatted;
        out += '\n';

        indent += fmt_indent_delta(formatted);
        if (indent < 0) indent = 0;
    }

    // Ensure exactly one trailing newline — but leave a fully-empty file
    // alone (don't inject a newline into a 0-byte file).
    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')
        out.pop_back();
    if (!out.empty() && out.back() != '\n') out += '\n';
    return out;
}

// `quirk doc <file-or-dir>...` — print docstrings + signatures from one
// or more Quirk source files (or every `.quirk` under a directory).
// Cheap surface-area view of a package: useful for exploring stdlib
// modules without opening the source, and for piping into a docs site
// via `--md`.
//
// Recognises the `---…---` docstring convention from
// `tools/gen_stdlib_docs.py`: a fenced block on its own lines
// followed by a `(extern )?(define|struct|enum|type|interface)`
// header. Prints signature + indented body per entry.
//
// Flags:
//   --md   emit GitHub-flavoured markdown (`##` name, fenced signature,
//          docstring paragraph) instead of the coloured terminal view

// Extract (signature-line, docstring-body-lines, kind, name) tuples from
// a Quirk source file. Returns empty on unreadable files (caller warns).
struct DocEntry {
    std::string kind, name, signature;
    std::vector<std::string> body;
};
static std::vector<DocEntry> doc_extract(const std::string& path) {
    std::vector<DocEntry> out;
    std::ifstream in(path);
    if (!in) return out;
    std::stringstream buf; buf << in.rdbuf();
    std::string src = buf.str();
    std::vector<std::string> lines;
    {
        std::istringstream iss(src);
        for (std::string ln; std::getline(iss, ln); ) lines.push_back(ln);
    }
    static const std::regex reHeader(
        R"(^\s*(?:extern\s+)?(define|struct|enum|type|interface)\s+([A-Za-z_][A-Za-z_0-9]*).*$)");
    auto is_fence = [](const std::string& l) {
        auto b = l.find_first_not_of(" \t");
        auto e = l.find_last_not_of(" \t");
        return b != std::string::npos && l.substr(b, e - b + 1) == "---";
    };
    size_t i = 0;
    while (i < lines.size()) {
        if (!is_fence(lines[i])) { i++; continue; }
        std::vector<std::string> body;
        size_t j = i + 1;
        while (j < lines.size() && !is_fence(lines[j])) { body.push_back(lines[j]); j++; }
        if (j >= lines.size()) { i = j; continue; }
        size_t k = j + 1;
        while (k < lines.size() && lines[k].find_first_not_of(" \t") == std::string::npos) k++;
        if (k >= lines.size()) { i = k; continue; }
        std::smatch m;
        if (!std::regex_match(lines[k], m, reHeader)) { i = k; continue; }
        out.push_back({m[1].str(), m[2].str(), lines[k], body});
        i = k + 1;
    }
    return out;
}

// Expand each arg into a list of `.quirk` files: files pass through,
// directories are walked recursively.
static std::vector<std::string> doc_expand_paths(const std::vector<std::string>& args) {
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& a : args) {
        if (a.size() > 2 && a[0] == '-' && a[1] == '-') continue;  // flag
        if (fs::is_directory(a, ec)) {
            for (auto& e : fs::recursive_directory_iterator(a, ec)) {
                if (!e.is_regular_file()) continue;
                if (quirk_src::is_source(e.path().string())) files.push_back(e.path().string());
            }
        } else {
            files.push_back(a);
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

static int cmd_doc(const std::vector<std::string>& args) {
    bool asMarkdown = false;
    std::vector<std::string> positional;
    for (const auto& a : args) {
        if (a == "--md")             asMarkdown = true;
        else if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk doc [--md] <file-or-dir>...\n"
                "    Print docstrings + signatures from Quirk source files.\n"
                "    Directories are walked recursively for `.qk` / `.quirk` files.\n"
                "    Recognises the `---…---` docstring convention (fenced\n"
                "    block immediately before a define/struct/enum/type).\n"
                "\n"
                "    --md   emit GitHub-flavoured markdown instead of coloured\n"
                "           terminal output\n";
            return 0;
        }
        else if (!a.empty() && a[0] == '-') {
            log::err("quirk doc: unknown flag `" + a + "`");
            return 1;
        }
        else positional.push_back(a);
    }
    if (positional.empty()) {
        std::cout <<
            "quirk doc [--md] <file-or-dir>...\n"
            "    Print docstrings + signatures from Quirk source files.\n"
            "    Directories are walked recursively for `.qk` / `.quirk` files.\n";
        return 1;
    }
    auto files = doc_expand_paths(positional);
    int total = 0;
    for (const auto& path : files) {
        auto entries = doc_extract(path);
        // Detect unreadable file (empty result + not a valid empty file).
        if (entries.empty()) {
            std::ifstream in(path);
            if (!in) { log::err("cannot read " + path); return 1; }
            continue;
        }
        if (asMarkdown) {
            std::cout << "# " << path << "\n\n";
            for (const auto& e : entries) {
                std::cout << "## `" << e.name << "` — `" << e.kind << "`\n\n"
                          << "```quirk\n" << e.signature << "\n```\n\n";
                for (const auto& dl : e.body) std::cout << dl << "\n";
                std::cout << "\n";
                total++;
            }
        } else {
            std::cout << "\n" << log::bold(path) << "\n"
                      << std::string(path.size(), '=') << "\n";
            for (const auto& e : entries) {
                std::cout << "\n" << log::bold(e.name) << "  "
                          << log::dim("(" + e.kind + ")") << "\n"
                          << "    " << e.signature << "\n";
                for (const auto& dl : e.body) std::cout << "    " << dl << "\n";
                total++;
            }
        }
    }
    if (total == 0) {
        if (!asMarkdown) log::note("no documented entries found");
        return 0;
    }
    if (!asMarkdown) {
        std::cout << "\n" << log::dim(
            std::to_string(total) + (total == 1 ? " entry" : " entries")) << "\n";
    }
    return 0;
}

// `quirk fmt [--check|--stdout|--diff] <file>...`
//   no flag   → format each file in place (no-op if already formatted)
//   --check   → exit 1 if any file would change (prints names); useful in CI
//   --stdout  → print formatted output to stdout, don't write back
//   --diff    → print a unified diff of what --check would change (CI-friendly
//               review workflow — see exactly which lines a --check flagged)
static int cmd_fmt(const std::vector<std::string>& args) {
    bool checkOnly = false;
    bool toStdout  = false;
    bool showDiff  = false;
    std::vector<std::string> files;
    for (auto& a : args) {
        if (a == "--check")       checkOnly = true;
        else if (a == "--stdout") toStdout  = true;
        else if (a == "--diff") { checkOnly = true; showDiff = true; }
        else if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk fmt [--check|--stdout|--diff] <file>...\n"
                "    Reformat Quirk source files to a canonical style.\n"
                "    --check    exit 1 if any file would change, list them\n"
                "    --stdout   print formatted output, don't modify files\n"
                "    --diff     print unified diff of pending changes (implies --check)\n"
                "    With no files, formats every .qk / .quirk file under the current directory.\n";
            return 0;
        }
        else if (a[0] == '-') {
            log::err("fmt: unknown flag '" + a + "'");
            return 1;
        }
        else files.push_back(a);
    }

    // Walk a directory tree for .quirk files, skipping the obvious noise dirs.
    // Used both for `quirk fmt` with no args (root = ".") and for directory
    // arguments like `quirk fmt libs/`.
    auto collectQkFiles = [](const fs::path& root, std::vector<std::string>& out) {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(root, ec);
             it != fs::recursive_directory_iterator() && !ec;
             it.increment(ec)) {
            const auto& e = *it;
            std::string fn = e.path().filename().string();
            if (e.is_directory(ec) && (fn == "packages" || fn == ".venv" ||
                                       fn == ".git"     || fn == "node_modules")) {
                it.disable_recursion_pending();
                continue;
            }
            if (e.is_regular_file(ec) && quirk_src::is_source(e.path().string()))
                out.push_back(e.path().string());
        }
    };

    // Expand any directory arguments into their contained .quirk files.
    // `quirk fmt libs/` now does the obvious thing instead of trying to
    // write to a directory.
    std::vector<std::string> expanded;
    for (auto& f : files) {
        std::error_code ec;
        if (fs::is_directory(f, ec)) collectQkFiles(f, expanded);
        else                          expanded.push_back(f);
    }
    files = std::move(expanded);

    // No files (and no args) → walk cwd.
    if (files.empty()) {
        if (args.empty() || (args.size() == 1 && (args[0] == "--check" || args[0] == "--stdout")))
            collectQkFiles(".", files);
    }

    if (files.empty()) {
        log::note("no files to format");
        return 0;
    }

    int wouldChange = 0;
    int changed     = 0;
    for (auto& f : files) {
        std::ifstream in(f);
        if (!in) { log::err("cannot read " + f); return 1; }
        std::stringstream buf; buf << in.rdbuf();
        std::string orig = buf.str();
        std::string out  = fmt_source(orig);

        if (toStdout) { std::cout << out; continue; }
        if (out == orig) continue;

        if (checkOnly) {
            if (showDiff) {
                // Line-by-line unified diff. Simple LCS-free
                // implementation: walk both files in parallel,
                // print differing lines with `-` / `+` prefixes.
                // Not a full unified-diff algorithm but enough
                // for review-in-CI use. Users who need proper
                // diffs can `--stdout | diff -u <orig>`.
                std::cout << "--- " << f << " (current)\n";
                std::cout << "+++ " << f << " (formatted)\n";
                std::istringstream aiss(orig), biss(out);
                std::vector<std::string> aLines, bLines;
                for (std::string ln; std::getline(aiss, ln); ) aLines.push_back(ln);
                for (std::string ln; std::getline(biss, ln); ) bLines.push_back(ln);
                size_t n = std::max(aLines.size(), bLines.size());
                for (size_t i = 0; i < n; i++) {
                    const std::string& al = i < aLines.size() ? aLines[i] : "";
                    const std::string& bl = i < bLines.size() ? bLines[i] : "";
                    if (al != bl) {
                        if (i < aLines.size())
                            std::cout << log::RED() << "-" << al << log::RESET() << "\n";
                        if (i < bLines.size())
                            std::cout << log::GREEN() << "+" << bl << log::RESET() << "\n";
                    }
                }
                std::cout << "\n";
            } else {
                // Locate first differing line for a compact CI hint:
                // "would format: path (12 lines differ, first at :47)".
                // Beats a naked filename when a big-repo CI check
                // is trying to tell you which file to open first.
                std::istringstream aiss(orig), biss(out);
                std::vector<std::string> aLines, bLines;
                for (std::string ln; std::getline(aiss, ln); ) aLines.push_back(ln);
                for (std::string ln; std::getline(biss, ln); ) bLines.push_back(ln);
                int firstDiff = -1, diffCount = 0;
                size_t n = std::max(aLines.size(), bLines.size());
                for (size_t i = 0; i < n; i++) {
                    const std::string& al = i < aLines.size() ? aLines[i] : "";
                    const std::string& bl = i < bLines.size() ? bLines[i] : "";
                    if (al != bl) {
                        if (firstDiff < 0) firstDiff = (int)i + 1;
                        diffCount++;
                    }
                }
                std::cout << "would format: " << f;
                if (firstDiff > 0) {
                    std::cout << "  " << log::dim(
                        "(" + std::to_string(diffCount) + " line"
                        + (diffCount == 1 ? "" : "s")
                        + " differ, first at :" + std::to_string(firstDiff) + ")");
                }
                std::cout << "\n";
            }
            wouldChange++;
            continue;
        }
        std::ofstream wf(f);
        if (!wf) { log::err("cannot write " + f); return 1; }
        wf << out;
        changed++;
        log::ok(f);
    }

    if (checkOnly) {
        if (wouldChange > 0) {
            std::cerr << wouldChange << " file(s) would be reformatted.\n";
            return 1;
        }
        log::note("all files already formatted");
        return 0;
    }
    if (!toStdout) {
        if (changed == 0) log::note("all files already formatted");
        else              log::step("Formatted", std::to_string(changed) + " file(s)");
    }
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk repl` — interactive shell.
//
// Maintains an in-memory session:
//   • `preamble`   — top-level declarations (use, define, struct, enum, type).
//                    Persists across every input.
//   • `state`      — variable bindings from `x := ...` lines. Re-evaluated
//                    on every input so later lines can reference them.
//   • current line — the expression or statement just typed. Run once.
//
// Each turn writes `<preamble>\n<state>\n<wrapper(current)>` to a temp file
// and execs the compiler on it via qplat::popen_cmd(). Slow per command (~100ms) but
// correct, and crucially insulates the REPL from JIT/codegen state leakage.
//
// Special commands:
//   :help / :h          show shortcuts
//   :quit / :q / Ctrl-D leave
//   :reset              wipe preamble + state
//   :state              show current session
// ─────────────────────────────────────────────────────────────────────────

// Net brace+paren balance for a line, ignoring strings and `//` comments.
// Used to detect "the user's input is incomplete, prompt for continuation."
static int repl_brace_balance(const std::string& line) {
    int depth = 0;
    bool inStr = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (!inStr && c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) { inStr = !inStr; continue; }
        if (inStr) continue;
        if (c == '{' || c == '(' || c == '[') depth++;
        else if (c == '}' || c == ')' || c == ']') depth--;
    }
    return depth;
}

// Classify a top-of-statement line by its first non-whitespace token. The
// REPL routes definitions to the preamble, `x := ...` bindings to the
// session state, statement-shaped lines (`print(x)`, `for ... { }`) get
// executed as-is, and value-bearing expressions are wrapped in `print(...)`
// so they display.
enum class ReplKind { Definition, Binding, Statement, Expression, Empty };
static ReplKind repl_classify(const std::string& src) {
    // Skip leading whitespace.
    size_t i = 0;
    while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\n')) i++;
    if (i >= src.size()) return ReplKind::Empty;

    // Top-level declarations.
    static const std::vector<std::string> defWords = {
        "define ", "struct ", "enum ",   "use ",
        "from ",   "type ",   "extern ", "interface ",
        "extend ",
    };
    for (auto& w : defWords)
        if (src.compare(i, w.size(), w) == 0) return ReplKind::Definition;

    // Statement-shaped keywords: re-running their first invocation is fine.
    static const std::vector<std::string> stmtWords = {
        "if ", "while ", "for ", "match ", "try ", "throw ",
        "return ", "break", "continue", "del ", "nonlocal ", "global ",
        "print(", "printf(", "write(", "writeln(",
    };
    for (auto& w : stmtWords)
        if (src.compare(i, w.size(), w) == 0) return ReplKind::Statement;

    // Assignment of any kind — declaration (`:=`) or reassignment (`=`,
    // `+=`, `-=`, …). All of them must persist in the session state so
    // later lines see the updated value.
    size_t eol = src.find('\n', i);
    if (eol == std::string::npos) eol = src.size();
    std::string firstLine = src.substr(i, eol - i);
    if (firstLine.find(":=") != std::string::npos) return ReplKind::Binding;
    if (firstLine.find("+=") != std::string::npos
     || firstLine.find("-=") != std::string::npos
     || firstLine.find("*=") != std::string::npos
     || firstLine.find("/=") != std::string::npos
     || firstLine.find("%=") != std::string::npos) return ReplKind::Binding;
    // Plain `x = expr` (single `=`, not part of `==`, `=>`, `<=`, `>=`, `!=`, `:=`).
    for (size_t j = 0; j + 1 < firstLine.size(); j++) {
        if (firstLine[j] != '=') continue;
        char nxt = firstLine[j + 1];
        char prv = j > 0 ? firstLine[j - 1] : '\0';
        if (nxt == '=' || nxt == '>') continue;
        if (prv == '!' || prv == '<' || prv == '>' || prv == ':' || prv == '=') continue;
        // Inside a string literal? cheap check — count quotes before this `=`.
        size_t quotes = 0;
        for (size_t k = 0; k < j; k++) if (firstLine[k] == '"') quotes++;
        if (quotes % 2 == 1) continue;
        return ReplKind::Binding;
    }

    return ReplKind::Expression;
}

// Drive one REPL turn: compose the program, write it, exec the compiler,
// stream output back. Returns 0 on success (we keep going either way —
// the REPL only exits on :quit or EOF).
static int repl_run_program(const std::string& fullProgram, const fs::path& tmp) {
    {
        std::ofstream out(tmp);
        out << fullProgram;
    }
    // Use the running quirk binary so we don't depend on PATH.
    std::string cmd = self_binary() + " " + tmp.string() + " 2>&1";
    FILE* p = qplat::popen_cmd(cmd.c_str(), "r");
    if (!p) { log::err("repl: failed to spawn compiler"); return 1; }
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof(buf), p)) std::cout.write(buf, n);
    int rc = pclose(p);
    std::cout.flush();
    return rc == 0 ? 0 : 1;
}

static int cmd_repl(const std::vector<std::string>& args) {
    for (auto& a : args) {
        if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk repl\n"
                "    Interactive Quirk shell. Type expressions to evaluate them;\n"
                "    type definitions to add them to the session.\n"
                "      :help / :h     show this message\n"
                "      :quit / :q     exit (or Ctrl-D)\n"
                "      :reset         clear the session\n"
                "      :state         show the current session program\n";
            return 0;
        }
    }

    std::cout << log::bold("Quirk REPL") << " " << QUIRK_VERSION
              << log::dim("  — :help for shortcuts, :quit to exit") << "\n";

    fs::path tmp = fs::temp_directory_path() / ("quirk_repl_" + std::to_string(getpid()) + ".quirk");
    std::vector<std::string> preamble;     // top-level decls (define, struct, ...)
    std::vector<std::string> state;        // `x := ...` lines (re-evaluated each turn)

    // Persistent history at ~/.quirk/repl_history (capped at 1000 entries).
    // linenoise falls back to plain fgets on non-TTY stdin (piped input)
    // so scripted REPL sessions still work; arrow-key recall + line edit
    // only activate when stdin is a real terminal.
    fs::path histPath;
    if (const char* home = qplat::home_env()) {
        histPath = fs::path(home) / ".quirk" / "repl_history";
        std::error_code ec;
        fs::create_directories(histPath.parent_path(), ec);
        linenoiseHistoryLoad(histPath.string().c_str());
    }
    linenoiseHistorySetMaxLen(1000);

    std::string carry;                     // unfinished multi-line input
    bool active = true;
    while (active) {
        // Prompt: `>>> ` fresh, `... ` continuation. Embedding ANSI codes
        // in the prompt is fine — linenoise computes the visible width by
        // stripping `\033[...m` sequences when deciding cursor placement.
        std::string prompt = (carry.empty()
            ? std::string(log::CYAN()) + ">>> " + log::RESET()
            : std::string(log::DIM())  + "... " + log::RESET());
        char* raw = linenoise(prompt.c_str());
        if (!raw) { std::cout << "\n"; break; }
        std::string line = raw;
        linenoiseFree(raw);
        // Only fresh (non-continuation) lines go into history. Mid-block
        // continuation lines would clutter recall without being useful
        // on their own.
        if (carry.empty() && !line.empty()) linenoiseHistoryAdd(line.c_str());

        // ── Meta commands (only at top level, not mid-multi-line) ──────
        if (carry.empty() && !line.empty() && line[0] == ':') {
            std::string cmd = line.substr(1);
            // Strip trailing whitespace from the command.
            while (!cmd.empty() && (cmd.back() == ' ' || cmd.back() == '\t' || cmd.back() == '\r'))
                cmd.pop_back();
            if (cmd == "quit" || cmd == "q") break;
            if (cmd == "help" || cmd == "h") {
                std::cout <<
                    "  :quit / :q     exit the REPL\n"
                    "  :reset         clear session preamble + state\n"
                    "  :state         print the assembled program\n"
                    "  :help / :h     this list\n";
                continue;
            }
            if (cmd == "reset") {
                preamble.clear(); state.clear();
                log::note("session cleared");
                continue;
            }
            if (cmd == "state") {
                std::cout << log::dim("// preamble:\n");
                for (auto& p : preamble) std::cout << p << "\n";
                std::cout << log::dim("// state:\n");
                for (auto& s : state) std::cout << s << "\n";
                continue;
            }
            log::warn("unknown command ':" + cmd + "' — try :help");
            continue;
        }

        // Accumulate multi-line input until braces balance.
        carry += (carry.empty() ? "" : "\n") + line;
        int depth = repl_brace_balance(carry);
        if (depth > 0) continue;          // still inside an open block
        if (depth < 0) { log::warn("unbalanced bracket — discarded"); carry.clear(); continue; }

        // Empty line — drop and reprompt.
        std::string toEval = std::move(carry);
        carry.clear();
        bool blank = true;
        for (char c : toEval) if (c != ' ' && c != '\t' && c != '\n') { blank = false; break; }
        if (blank) continue;

        ReplKind kind = repl_classify(toEval);

        // ── Compose the program for this turn ──────────────────────────
        std::ostringstream program;
        for (auto& p : preamble) program << p << "\n";
        if (kind == ReplKind::Definition) {
            program << toEval << "\n";
            // Minimal main so the compiler has an entry point.
            program << "define main() -> void {\n";
            for (auto& s : state) program << "    " << s << "\n";
            program << "}\n";
        } else {
            program << "define main() -> void {\n";
            for (auto& s : state) program << "    " << s << "\n";
            if (kind == ReplKind::Binding || kind == ReplKind::Statement) {
                // Bindings + statement-shaped lines (print/if/for/...) run as-is.
                program << "    " << toEval << "\n";
            } else { // Expression — wrap in print() so the value shows up.
                program << "    print(" << toEval << ")\n";
            }
            program << "}\n";
        }

        int rc = repl_run_program(program.str(), tmp);

        // Only commit to session state if the run succeeded — keeps the
        // session from accumulating broken lines.
        if (rc == 0) {
            if (kind == ReplKind::Definition) preamble.push_back(toEval);
            else if (kind == ReplKind::Binding) state.push_back(toEval);
        }
    }

    std::error_code ec; fs::remove(tmp, ec);
    if (!histPath.empty()) linenoiseHistorySave(histPath.string().c_str());
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk test` — discover and run *_test.quirk files.
//
// Walks the given directory (or `./tests` by default) for files matching
// `*_test.quirk`, invokes `<self> run <file>` on each, and parses the test
// framework's "N passed" / "N failed" summary out of stdout. A file is a
// failure if it exited non-zero, or its summary reports any failures, or
// it produced no summary at all (likely a crash or test file with no
// `test.run_all(...)` call).
//
// Exit code: 0 if every file's summary is fully green, 1 otherwise.
// ─────────────────────────────────────────────────────────────────────────

struct TestFileResult {
    std::string file;
    int passed = 0;
    int failed = 0;
    int exitCode = 0;
    bool sawSummary = false;
    std::string tail;     // last lines of output for diagnostic display
    // `define test_*()` files: one entry per test, from the generated
    // runner's `##quirk-test:` marker lines (see testHarnessSource).
    struct Case { std::string name; bool ok = false; std::string output; bool ran = true; };
    std::vector<Case> cases;
    bool structured = false;
};

// A traceback line for the runner `main()` quirk test generates: it has no
// source line under it, so it's just noise in a test's failure.
static bool is_generated_main_frame(const std::string& line, const std::string& next) {
    return line.rfind("  File \"", 0) == 0 && line.size() > 9 &&
           line.compare(line.size() - 9, 9, ", in main") == 0 &&
           next.rfind("    ", 0) != 0;
}

// Run one test file: spawn `<self> run <file>` and parse the framework's
// summary. The framework prints either "N passed" (success) or
// "M failed, N passed (of T)" (failure). We scan stdout for both shapes
// to support repeated runs (some test files invoke run_all more than once).
//
// `timeoutSecs` caps the wall-clock runtime — tests that bind sockets or
// wait on stdin would otherwise wedge the entire suite. We shell out to
// `timeout(1)` from coreutils (always present on Linux); on a kill the
// exit code surfaces as 124 and the file shows up as a failure with a
// "(timeout)" annotation. 0 disables the cap.
static TestFileResult run_one_test_file(const fs::path& file, int timeoutSecs,
                                        const std::string& onlyTests = "") {
    TestFileResult r;
    r.file = file.string();
    // QUIRK_DEBUG_SKIP=1 turns any `debug.breakpoint()` left in the
    // source into a no-op so tests never hang waiting on stdin.
    // Anyone wanting an interactive break should `quirk run` the file
    // directly.
    // coreutils `timeout`; macOS has none by default (Homebrew installs it
    // as `gtimeout`). Without either the cap is skipped.
    static const std::string timeoutBin = [] {
#ifdef _WIN32
        return std::string();           // no timeout(1): the cap is skipped
#else
        if (qplat::have_command("timeout")) return std::string("timeout");
        if (qplat::have_command("gtimeout")) return std::string("gtimeout");
        return std::string();
#endif
    }();
    std::string cmd;
    if (timeoutSecs > 0 && !timeoutBin.empty()) {
        cmd = timeoutBin + " --foreground " + std::to_string(timeoutSecs) + "s ";
    }
    // --test-harness: a file of `define test_*()` functions (no main) gets a
    // generated runner; files with their own main() run unchanged.
#ifdef _WIN32
    // No env(1): set it here (the child inherits it); cmd.exe quotes with ".
    setenv("QUIRK_DEBUG_SKIP", "1", 1);
    cmd += "\"" + self_binary() + "\" run --test-harness"
        + (onlyTests.empty() ? std::string() : " \"--test-k=" + onlyTests + "\"")
        + " \"" + file.string() + "\" 2>&1";
#else
    std::string k;
    for (char c : onlyTests) { if (c == '\'') k += "'\\''"; else k += c; }
    cmd += "env QUIRK_DEBUG_SKIP=1 \"" + self_binary()
        + "\" run --test-harness"
        + (onlyTests.empty() ? std::string() : " '--test-k=" + k + "'")
        + " \"" + file.string() + "\" 2>&1";
#endif
    FILE* pipe = qplat::popen_cmd(cmd.c_str(), "r");
    if (!pipe) { r.failed = 1; r.exitCode = -1; return r; }
    std::string out;
    char buf[4096];
    while (fgets(buf, sizeof(buf), pipe)) out += buf;
    int rc = pclose(pipe);
    r.exitCode = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;

    // Parse every "N passed" and "M failed, N passed" line. Multiple
    // summaries in one file are summed.
    std::istringstream iss(out);
    std::string line;
    std::vector<std::string> lines;
    TestFileResult::Case* open = nullptr;
    std::vector<std::string> planned;   // every test the runner will call
    while (std::getline(iss, line)) {
        // Generated-runner markers: one test's output sits between them.
        static const std::string kStart = "##quirk-test:start ",
                                 kPass  = "##quirk-test:pass ",
                                 kFail  = "##quirk-test:fail ";
        if (line.rfind("##quirk-test:begin", 0) == 0) {
            r.structured = true;
            std::istringstream names(line.substr(18));
            for (std::string n; names >> n; ) planned.push_back(n);
            continue;
        }
        if (line.rfind(kStart, 0) == 0) {
            r.structured = true;
            r.cases.push_back({line.substr(kStart.size()), false, ""});
            open = &r.cases.back();
            continue;
        }
        if (open && (line.rfind(kPass, 0) == 0 || line.rfind(kFail, 0) == 0)) {
            open->ok = line.rfind(kPass, 0) == 0;
            open = nullptr;
            continue;
        }
        if (open) { open->output += line + "\n"; continue; }
        lines.push_back(line);

        // Strip ANSI escapes so "\x1b[32m12 passed\x1b[0m" matches.
        std::string stripped;
        for (size_t i = 0; i < line.size(); i++) {
            if (line[i] == '\x1b' && i + 1 < line.size() && line[i + 1] == '[') {
                while (i < line.size() && line[i] != 'm') i++;
                continue;
            }
            stripped += line[i];
        }

        // "M failed, N passed (of T)"
        size_t fpos = stripped.find(" failed, ");
        if (fpos != std::string::npos) {
            try {
                size_t mstart = fpos;
                while (mstart > 0 && std::isdigit(static_cast<unsigned char>(stripped[mstart - 1]))) mstart--;
                int f = std::stoi(stripped.substr(mstart, fpos - mstart));
                size_t ppos = stripped.find(" passed", fpos);
                if (ppos != std::string::npos) {
                    size_t pstart = ppos;
                    while (pstart > 0 && std::isdigit(static_cast<unsigned char>(stripped[pstart - 1]))) pstart--;
                    int p = std::stoi(stripped.substr(pstart, ppos - pstart));
                    r.failed += f;
                    r.passed += p;
                    r.sawSummary = true;
                    continue;
                }
            } catch (...) {}
        }

        // "N passed" — bare success line, only if no leading "failed" word.
        size_t ppos = stripped.find(" passed");
        if (ppos != std::string::npos && stripped.find("failed") == std::string::npos) {
            try {
                size_t pstart = ppos;
                while (pstart > 0 && std::isdigit(static_cast<unsigned char>(stripped[pstart - 1]))) pstart--;
                if (pstart < ppos) {
                    int p = std::stoi(stripped.substr(pstart, ppos - pstart));
                    r.passed += p;
                    r.sawSummary = true;
                }
            } catch (...) {}
        }
    }

    if (r.structured) {
        // A test that never reported crashed the process (or hit the
        // timeout) — the tests after it didn't run.
        if (open) open->output += r.exitCode == 124 ? "(timed out)\n" : "(the test crashed the process)\n";
        // Tests after a crash never started: list them as not run.
        for (const auto& n : planned) {
            bool seen = false;
            for (auto& c : r.cases) if (c.name == n) { seen = true; break; }
            if (!seen) r.cases.push_back({n, false, "", false});
        }
        r.passed = r.failed = 0;
        for (auto& c : r.cases) {
            if (!c.ran) continue;
            (c.ok ? r.passed : r.failed)++;
            std::istringstream os(c.output);
            std::vector<std::string> ol;
            for (std::string l; std::getline(os, l); ) ol.push_back(l);
            std::string kept;
            for (size_t i = 0; i < ol.size(); i++)
                if (!is_generated_main_frame(ol[i], i + 1 < ol.size() ? ol[i + 1] : ""))
                    kept += ol[i] + "\n";
            c.output = kept;
        }
        r.sawSummary = true;
    } else if (!r.sawSummary) {
        // A plain main() test file is one test: it passed if it exited 0.
        (r.exitCode == 0 ? r.passed : r.failed) = 1;
        r.sawSummary = true;
    }

    // Keep the last ~15 lines for the tail diagnostic on failure.
    size_t start = lines.size() > 15 ? lines.size() - 15 : 0;
    for (size_t i = start; i < lines.size(); i++) r.tail += lines[i] + "\n";
    return r;
}

static int cmd_test(const std::vector<std::string>& argsIn) {
    // `--watch`: run them again on every change (Watch.hpp), each run being
    // this same command without --watch.
    std::vector<std::string> args;
    bool watch = false;
    for (auto& a : argsIn) { if (a == "--watch") watch = true; else args.push_back(a); }
    if (watch) {
        std::string entry = "";
        for (size_t i = 0; i < args.size(); i++) {
            const std::string& a = args[i];
            if (a == "-k" || a == "--filter" || a == "--exclude" || a == "--timeout" || a == "-j" || a == "--jobs") { i++; continue; }
            if (!a.empty() && a[0] != '-') { entry = a; break; }
        }
        if (entry.empty()) {
            std::error_code ec;
            entry = fs::is_directory("tests", ec) ? "tests" : ".";
        }
        std::string bin = self_binary();
        std::vector<std::string> argv{bin, "test"};
        for (auto& a : args) argv.push_back(a);
        return qwatch::run(bin, argv, entry, false);
    }
    std::vector<std::string> roots;
    bool verbose = false;
    int  timeoutSecs = 30;           // 0 = no cap
    std::string filter;
    std::string onlyTests;           // -k: test-name substring
    std::vector<std::string> excludes;   // --exclude: skip files whose path contains these
    int jobs = 1;                    // -j: test files run at the same time
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk test [flags] [<path>...]\n"
                "    Run the tests in *_test.qk files (default: ./tests if it exists,\n"
                "    else the current directory; paths may be files or directories).\n"
                "\n"
                "    Every `define test_*()` in a test file is a test; each runs on its\n"
                "    own, so one failure doesn't stop the rest. Optional `setup()` /\n"
                "    `teardown()` run around each test. A file with its own main()\n"
                "    runs as one test (it fails when it exits non-zero).\n"
                "\n"
                "  --watch               Run them again each time a project file changes\n"
                "  -k <substr>           Run only tests whose name contains <substr>\n"
                "  -v, --verbose         Print each test's output, passing ones too\n"
                "  --filter <substr>     Run only files whose path contains <substr>\n"
                "  --exclude <substr>    Skip files whose path contains <substr> (repeatable)\n"
                "  --timeout <secs>      Per-file wall-clock cap (default 30, 0 = off)\n"
                "                        Tests over the cap fail with exit 124.\n"
                "  -j, --jobs <n>        Run <n> test files at the same time (default 1;\n"
                "                        0 = one per CPU). Results print in file order.\n";
            return 0;
        }
        if (a == "-v" || a == "--verbose") { verbose = true; continue; }
        if (a == "-k") {
            if (i + 1 >= args.size()) { log::err("test: -k needs a substring"); return 1; }
            onlyTests = args[++i]; continue;
        }
        if (a == "--exclude") {
            if (i + 1 >= args.size()) { log::err("test: --exclude needs a substring"); return 1; }
            excludes.push_back(args[++i]); continue;
        }
        if (a == "--filter") {
            if (i + 1 >= args.size()) { log::err("test: --filter needs a substring"); return 1; }
            filter = args[++i]; continue;
        }
        if (a == "-j" || a == "--jobs" || (a.rfind("-j", 0) == 0 && a.size() > 2 && std::isdigit((unsigned char)a[2]))) {
            std::string v = a.size() > 2 && a[1] == 'j' ? a.substr(2) : "";
            if (v.empty()) {
                if (i + 1 >= args.size()) { log::err("test: -j needs a number"); return 1; }
                v = args[++i];
            }
            try { jobs = std::stoi(v); }
            catch (...) { log::err("test: -j: not a number"); return 1; }
            if (jobs <= 0) jobs = std::max(1u, std::thread::hardware_concurrency());
            continue;
        }
        if (a == "--timeout") {
            if (i + 1 >= args.size()) { log::err("test: --timeout needs seconds"); return 1; }
            try { timeoutSecs = std::stoi(args[++i]); }
            catch (...) { log::err("test: --timeout: not a number"); return 1; }
            if (timeoutSecs < 0) timeoutSecs = 0;
            continue;
        }
        if (!a.empty() && a[0] == '-') {
            log::err("test: unknown flag '" + a + "'");
            return 1;
        }
        roots.push_back(a);
    }

    if (roots.empty()) {
        std::error_code ec;
        if (fs::is_directory("tests", ec)) roots.push_back("tests");
        else                                roots.push_back(".");
    }

    // Collect *_test.quirk files from each root (file paths pass through verbatim).
    std::vector<fs::path> files;
    for (auto& r : roots) {
        std::error_code ec;
        if (fs::is_regular_file(r, ec)) { files.emplace_back(r); continue; }
        if (!fs::is_directory(r, ec)) {
            log::err("test: not a file or directory: '" + r + "'");
            return 1;
        }
        for (auto it = fs::recursive_directory_iterator(r, ec);
             it != fs::recursive_directory_iterator() && !ec;
             it.increment(ec)) {
            const auto& e = *it;
            std::string fn = e.path().filename().string();
            if (e.is_directory(ec) && (fn == "packages" || fn == ".venv" ||
                                       fn == ".git"     || fn == "node_modules")) {
                it.disable_recursion_pending();
                continue;
            }
            if (e.is_regular_file(ec) && quirk_src::is_test_file(fn)) {
                files.push_back(e.path());
            }
        }
    }
    std::sort(files.begin(), files.end());

    if (!excludes.empty())
        files.erase(std::remove_if(files.begin(), files.end(), [&](const fs::path& p) {
            for (const auto& x : excludes) if (p.string().find(x) != std::string::npos) return true;
            return false;
        }), files.end());

    if (!filter.empty()) {
        auto before = files.size();
        files.erase(std::remove_if(files.begin(), files.end(),
            [&](const fs::path& p) { return p.string().find(filter) == std::string::npos; }),
            files.end());
        if (files.empty()) {
            log::note("no *_test.qk files match '" + filter + "' (was " + std::to_string(before) + " total)");
            return 0;
        }
    }

    if (files.empty()) {
        log::note("no *_test.qk files found");
        return 0;
    }

    // -k selects tests by name. A file with its own main() has no named
    // tests, so it runs only when its file name matches.
    if (!onlyTests.empty()) {
        static const std::regex hasMain(R"((^|\n)\s*define\s+main\s*\()");
        files.erase(std::remove_if(files.begin(), files.end(), [&](const fs::path& p) {
            std::ifstream in(p);
            std::stringstream ss; ss << in.rdbuf();
            return std::regex_search(ss.str(), hasMain) &&
                   p.filename().string().find(onlyTests) == std::string::npos;
        }), files.end());
        if (files.empty()) { log::note("no tests match -k '" + onlyTests + "'"); return 0; }
    }

    std::cout << log::bold("Running ") << files.size() << " test file(s)\n\n";

    int totalPassed = 0, totalFailed = 0, filesOk = 0, filesFail = 0;
    std::vector<TestFileResult> failures;

    // -j: workers run the files (each its own `quirk run`), the loop below
    // prints each one's result in file order as soon as it's there.
#ifdef _WIN32
    setenv("QUIRK_DEBUG_SKIP", "1", 1);     // (once, before the workers: run_one_test_file sets it too)
#endif
    std::vector<TestFileResult> results(files.size());
    std::vector<double> seconds(files.size(), 0.0);
    std::vector<char> ready(files.size(), 0);
    std::mutex readyMu;
    std::condition_variable readyCv;
    std::atomic<size_t> nextFile{0};
    std::vector<std::thread> workers;
    int nWorkers = std::max(1, std::min<int>(jobs, (int)files.size()));
    for (int w = 0; w < nWorkers; w++) {
        workers.emplace_back([&]() {
            for (;;) {
                size_t i = nextFile++;
                if (i >= files.size()) return;
                auto t0 = std::chrono::steady_clock::now();
                TestFileResult res = run_one_test_file(files[i], timeoutSecs, onlyTests);
                double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                {
                    std::lock_guard<std::mutex> lk(readyMu);
                    results[i] = std::move(res);
                    seconds[i] = s;
                    ready[i] = 1;
                }
                readyCv.notify_all();
            }
        });
    }
    auto took = [](double s) {
        char b[32];
        std::snprintf(b, sizeof(b), s < 10 ? "%.1fs" : "%.0fs", s);
        return std::string(b);
    };

    for (size_t idx = 0; idx < files.size(); idx++) {
        const fs::path& f = files[idx];
        // Print the in-progress marker only on a TTY; piped output would
        // show both the "…" and final lines, which is noisy.
        bool tty = log::stdout_is_tty();
        if (tty) std::cout << log::dim("  …") << " " << f.string() << std::flush;
        TestFileResult res;
        double secs = 0;
        {
            std::unique_lock<std::mutex> lk(readyMu);
            readyCv.wait(lk, [&]() { return ready[idx] != 0; });
            res = std::move(results[idx]);
            secs = seconds[idx];
        }
        totalPassed += res.passed;
        totalFailed += res.failed;
        // A file is a failure only if the process itself didn't exit 0.
        // Cases counted out of "M failed, N passed" lines are surfaced in
        // the summary but don't decide pass/fail on their own — files like
        // tests/test_test.quirk deliberately include failing cases inside a
        // meta-check and exit 0 when the framework correctly counts them.
        bool fileGreen = res.exitCode == 0;

        // Erase the in-progress line so the final status glyph stands alone.
        if (tty) std::cout << "\r\x1b[2K";
        // Compose the per-file case tally consistently across both
        // outcomes — always show "N passed, M failed" when either
        // count is positive. Previously the green branch printed
        // only "(N passed)", hiding the fact that some meta-tests
        // (test_test.quirk) exit-0 while reporting internal
        // failures — leaving the summary line and the per-file
        // line contradicting each other.
        std::string tally;
        if (res.sawSummary && (res.passed > 0 || res.failed > 0)) {
            tally = "(" + std::to_string(res.passed) + " passed";
            if (res.failed > 0)
                tally += ", " + std::to_string(res.failed) + " failed";
            tally += ")";
        }
        if (fileGreen) {
            filesOk++;
            std::cout << "  " << log::GREEN() << "✓" << log::RESET() << " "
                      << f.string();
            if (!tally.empty())
                std::cout << "  " << log::dim(tally);
            std::cout << "  " << log::dim(took(secs)) << "\n";
        } else {
            filesFail++;
            failures.push_back(res);
            std::cout << "  " << log::RED() << "✗" << log::RESET() << " "
                      << f.string();
            if (res.exitCode == 124)
                std::cout << "  " << log::dim("(timeout)");
            else if (!res.structured && res.passed + res.failed <= 1)
                std::cout << "  " << log::dim("(exit " + std::to_string(res.exitCode) + ")");
            else if (!tally.empty())
                std::cout << "  " << log::dim(tally);
            std::cout << "  " << log::dim(took(secs)) << "\n";
        }

        if (res.structured) {
            if (res.cases.empty())
                std::cout << "      " << log::dim(onlyTests.empty() ? "(no test_* functions)"
                                                                     : "(no tests match -k)") << "\n";
            for (auto& c : res.cases) {
                if (!c.ran) {
                    std::cout << "      " << log::dim("- " + c.name + " (not run: an earlier test crashed)") << "\n";
                    continue;
                }
                std::cout << "      " << (c.ok ? std::string(log::GREEN()) + "✓" : std::string(log::RED()) + "✗")
                          << log::RESET() << " " << c.name << "\n";
                if (verbose && !c.output.empty()) {
                    std::istringstream os(c.output);
                    for (std::string l; std::getline(os, l); ) std::cout << "          " << log::dim(l) << "\n";
                }
            }
        } else if (verbose) {
            std::cout << log::dim("─── output ───") << "\n" << res.tail
                      << log::dim("──────────────") << "\n";
        }
    }

    for (auto& t : workers) t.join();      // (all done: every result was printed)

    std::cout << "\n";
    if (filesFail > 0) {
        std::cout << log::bold("Failures:") << "\n";
        for (auto& res : failures) {
            if (res.structured) {
                // Each failed test with what it printed (its traceback).
                for (auto& c : res.cases) {
                    if (c.ok || !c.ran) continue;
                    std::cout << log::RED() << "  " << res.file << " :: " << c.name << log::RESET() << "\n";
                    std::istringstream os(c.output);
                    for (std::string l; std::getline(os, l); ) std::cout << "      " << l << "\n";
                    std::cout << "\n";
                }
                // Compile errors and the like come before the first test.
                if (res.cases.empty() && !res.tail.empty()) {
                    std::cout << log::RED() << "  " << res.file << log::RESET() << "\n";
                    std::istringstream iss(res.tail);
                    for (std::string l; std::getline(iss, l); ) std::cout << "      " << l << "\n";
                    std::cout << "\n";
                }
                continue;
            }
            std::cout << log::RED() << "  " << res.file << log::RESET() << "\n";
            // Indent the captured tail.
            std::istringstream iss(res.tail);
            std::string line;
            while (std::getline(iss, line)) std::cout << "      " << line << "\n";
            std::cout << "\n";
        }
    }

    // Two-tier summary: file-level results first (did each file
    // finish cleanly), then case-level (individual assertions
    // across all files). Adds "files:" / "cases:" prefixes so
    // the two rows can't be confused for each other — the old
    // layout ran the counts together on one line, making
    // "0 failed · 1 failed" read like a contradiction.
    int totalCases = totalPassed + totalFailed;
    int totalFiles = filesOk + filesFail;
    std::cout << log::bold("Summary:") << "\n"
              << "  files: "
              << log::GREEN() << filesOk << " ok" << log::RESET()
              << ", "
              << (filesFail > 0 ? log::RED() : log::DIM())
              << filesFail << " failed" << log::RESET()
              << log::dim(" / " + std::to_string(totalFiles) + " total")
              << "\n"
              << "  tests: "
              << log::GREEN() << totalPassed << " passed" << log::RESET()
              << ", "
              << (totalFailed > 0 ? log::RED() : log::DIM())
              << totalFailed << " failed" << log::RESET()
              << log::dim(" / " + std::to_string(totalCases) + " total")
              << "\n";

    return filesFail == 0 ? 0 : 1;
}

// `quirk pkg check` — validate ./quirk.toml and the package layout without
// registering. Pure read-only diagnostic, safe to run any time.
static int cmd_check(const std::vector<std::string>&) {
    Manifest m;
    if (!read_manifest("quirk.toml", m)) {
        std::cerr << "check: no ./quirk.toml here\n";
        return 1;
    }
    std::cout << "Checking " << (m.name.empty() ? std::string("(unnamed)") : m.name)
              << " " << m.version << "\n\n";
    auto findings = validate_package(m);
    int errs = print_findings(findings);
    return errs > 0 ? 1 : 0;
}

// Bump one component of a semver-ish version string. Drops any pre-release
// or build suffix. Unknown component falls back to patch.
static std::string bump_version(const std::string& version, const std::string& part) {
    auto v = parse_version(version);                  // [major, minor, patch]
    if      (part == "major") { v[0]++; v[1] = 0; v[2] = 0; }
    else if (part == "minor") {          v[1]++; v[2] = 0; }
    else                       {                  v[2]++;     }   // default: patch
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]);
}

// Rewrite `version = "..."` in a manifest file in place. Doesn't touch
// anything else (preserves comments / formatting around it). If no version
// line exists, appends one near the top.
static int rewrite_manifest_version(const fs::path& path, const std::string& newVersion) {
    std::ifstream in(path);
    if (!in) return 1;
    std::string content((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
    in.close();

    // Replace the first line that starts with `version` (optional whitespace).
    std::regex versionLine(R"((^|\n)([ \t]*version[ \t]*=[ \t]*)\"[^\"]*\")");
    if (std::regex_search(content, versionLine)) {
        content = std::regex_replace(content, versionLine,
                                     "$1$2\"" + newVersion + "\"",
                                     std::regex_constants::format_first_only);
    } else {
        // No version line — prepend one.
        content = "version = \"" + newVersion + "\"\n" + content;
    }
    std::ofstream out(path);
    out << content;
    return 0;
}

// `quirk pkg release [--bump patch|minor|major] [--no-push]` — validate,
// tag the current `version` from quirk.toml as `vX.Y.Z`, and push.
static int cmd_release(const std::vector<std::string>& args) {
    std::string bumpPart;
    bool push = true;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--bump") {
            if (i + 1 >= args.size()) {
                std::cerr << "release: --bump requires patch|minor|major\n";
                return 1;
            }
            bumpPart = args[++i];
            if (bumpPart != "patch" && bumpPart != "minor" && bumpPart != "major") {
                std::cerr << "release: --bump must be one of: patch, minor, major\n";
                return 1;
            }
        } else if (args[i] == "--no-push") {
            push = false;
        } else {
            std::cerr << "release: unknown flag '" << args[i] << "'\n";
            return 1;
        }
    }

    if (!fs::exists("quirk.toml")) {
        std::cerr << "release: no ./quirk.toml here\n";
        return 1;
    }
    if (!fs::is_directory(".git")) {
        std::cerr << "release: not a git repo (run `git init` first)\n";
        return 1;
    }

    // Bump manifest version + commit, if --bump given.
    if (!bumpPart.empty()) {
        Manifest cur;
        if (!read_manifest("quirk.toml", cur) || cur.version.empty()) {
            std::cerr << "release: can't read current `version` from quirk.toml\n";
            return 1;
        }
        std::string next = bump_version(cur.version, bumpPart);
        std::cout << "Bumping " << cur.version << " → " << next << "\n";
        if (rewrite_manifest_version("quirk.toml", next) != 0) return 1;
        std::string cmd = "git add quirk.toml && git commit -m \"release v"
                       + next + "\" 2>&1";
        if (qplat::run_shell(cmd.c_str()) != 0) {
            std::cerr << "release: failed to commit version bump\n";
            return 1;
        }
    }

    // Read (possibly just-bumped) manifest.
    Manifest m;
    if (!read_manifest("quirk.toml", m) || m.version.empty()) {
        std::cerr << "release: invalid quirk.toml\n";
        return 1;
    }

    // Run the validation pipeline first.
    std::cout << "\nValidating " << m.name << " " << m.version << "\n\n";
    auto findings = validate_package(m);
    int errors = print_findings(findings);
    if (errors > 0) {
        std::cerr << "\nRelease aborted: fix the error(s) above first.\n";
        return 1;
    }
    std::cout << "\n";

    // Refuse if working tree is dirty (unless we just bumped, in which case
    // we committed cleanly).
    std::string status = capture("git status --porcelain");
    if (!status.empty()) {
        std::cerr << "release: working tree is dirty — commit or stash first\n";
        std::cerr << status << "\n";
        return 1;
    }

    std::string tag = "v" + m.version;

    // Refuse if the tag already exists.
    std::string existing = capture("git tag -l " + tag);
    if (!existing.empty()) {
        std::cerr << "release: tag '" << tag << "' already exists\n";
        std::cerr << "  Bump the version with --bump or delete the old tag:\n";
        std::cerr << "    git tag -d " << tag << " && git push origin :refs/tags/" << tag << "\n";
        return 1;
    }

    // Tag the current HEAD.
    std::string cmd = "git tag " + tag + " 2>&1";
    if (qplat::run_shell(cmd.c_str()) != 0) {
        std::cerr << "release: failed to create tag\n";
        return 1;
    }
    std::cout << "  ✓ tagged " << tag << "\n";

    if (push) {
        std::cout << "  ↑ pushing...\n";
        // Push the commit (if any) and the new tag. Bail early if the
        // branch push fails so the tag push doesn't quietly succeed on a
        // partial publish. Captured output is echoed in real-time AND
        // saved so we can emit a targeted hint for common auth failures.
        auto run_capture = [](const std::string& cmd) -> std::pair<int, std::string> {
            FILE* p = qplat::popen_cmd((cmd + " 2>&1").c_str(), "r");
            if (!p) return {-1, ""};
            char buf[1024]; std::string out;
            while (fgets(buf, sizeof(buf), p)) {
                std::cerr << buf;
                out += buf;
            }
            int rc = pclose(p);
            return {WEXITSTATUS(rc), out};
        };

        auto remote_url = capture("git remote get-url origin");
        std::string https_url = remote_url;
        // Best-effort SSH → HTTPS conversion. Used for the hint output AND
        // (when gh is in play) as the push target so gh's credential helper
        // actually gets invoked — credential helpers don't fire for SSH URLs.
        // git@github.com:owner/repo.git  →  https://github.com/owner/repo.git
        if (https_url.rfind("git@", 0) == 0) {
            size_t colon = https_url.find(':');
            if (colon != std::string::npos) {
                std::string host = https_url.substr(4, colon - 4);
                std::string path = https_url.substr(colon + 1);
                if (path.size() > 4 && path.substr(path.size() - 4) == ".git")
                    path = path.substr(0, path.size() - 4);
                https_url = "https://" + host + "/" + path;
            }
        }
        std::string https_with_git = https_url;
        if (https_with_git.size() < 4 ||
            https_with_git.substr(https_with_git.size() - 4) != ".git")
            https_with_git += ".git";

        // Publish ergonomics, in order of "least setup for the user":
        //   1. Built-in token from `quirk auth login` (preferred — zero
        //      external dependencies, just a browser flow Quirk owns).
        //   2. gh CLI if the user has run `gh auth login`.
        //   3. Plain `git push` against the configured remote (SSH/HTTPS
        //      with whatever credentials git has set up).
        //
        // The first path that's available wins. We always push to the
        // HTTPS URL when using a credential helper, since helpers don't
        // fire on SSH transports.
        std::string quirk_token = quirk_load_github_token();
        bool gh_installed = qplat::have_command("gh");
        bool gh_authed    = gh_installed
                         && (qplat::run_shell("gh auth status >/dev/null 2>&1") == 0);

        std::string push_pfx;
        std::string push_target;
        if (!quirk_token.empty()) {
            // Inline credential helper that prints the token at git's prompt.
            // Single-quoted command keeps the shell out of the variable.
            push_pfx = "git -c credential.helper= -c 'credential.helper=!f() { echo username=x-access-token; echo password="
                     + quirk_token + "; }; f'";
            push_target = https_with_git;
            std::cout << "  using token from `quirk auth login` (no SSH/PAT setup needed)\n";
        } else if (gh_authed) {
            push_pfx    = "git -c credential.helper='!gh auth git-credential'";
            push_target = https_with_git;
            std::cout << "  using gh CLI auth (no SSH/PAT setup needed)\n";
        } else {
            push_pfx    = "git";
            push_target = "origin";
        }

        auto diagnose = [&](const std::string& out, const std::string& step) {
            std::cerr << "\n";
            const std::string lo = [&](){ std::string s = out; for (auto& c : s) c = (char)std::tolower((unsigned char)c); return s; }();
            if (lo.find("denied to deploy key") != std::string::npos ||
                (lo.find("permission") != std::string::npos && lo.find("deploy key") != std::string::npos)) {
                log::err(step + ": SSH push rejected — your key is a deploy key without write access here");
                std::cerr << "    GitHub recognized your SSH key as a *deploy key* (per-repo, scoped) —\n"
                          << "    either it's registered on a different repo, or registered here as\n"
                          << "    read-only. Easiest fixes, in order of preference:\n\n";
                std::cerr << "    1. Use Quirk's built-in auth (zero external setup):\n"
                          << "         quirk auth login        # browser device flow, ~30s\n"
                          << "         quirk release           # retry\n\n";
                std::cerr << "    2. Use the `gh` CLI:\n"
                          << "         sudo apt install gh     # or: brew install gh\n"
                          << "         gh auth login\n"
                          << "         quirk release\n\n";
                std::cerr << "    3. Add your SSH key to your GitHub *account* (not as a deploy key):\n"
                          << "         https://github.com/settings/keys → New SSH key → paste ~/.ssh/id_ed25519.pub\n\n";
                std::cerr << "    4. Add a deploy key on this repo *with write access* ticked:\n"
                          << "         " << https_url << "/settings/keys\n"
                          << "       (If the list is empty, click `Add deploy key` and tick `Allow write access` on the form.)\n\n";
                std::cerr << "    5. Switch to HTTPS + a fine-grained PAT (Contents: read+write on this repo):\n"
                          << "         git remote set-url origin " << https_with_git << "\n";
            } else if (lo.find("could not read username") != std::string::npos ||
                       lo.find("authentication failed") != std::string::npos ||
                       lo.find("invalid username or password") != std::string::npos) {
                log::err(step + ": HTTPS authentication missing or invalid");
                std::cerr << "    git can't log in to the HTTPS remote. Either:\n";
                std::cerr << "      • Create a fine-grained PAT (Contents: read+write on this repo) and\n";
                std::cerr << "        configure a credential helper, or paste it at the next prompt;\n";
                std::cerr << "        https://github.com/settings/personal-access-tokens\n";
                std::cerr << "      • Or switch to SSH:\n";
                std::cerr << "          git remote set-url origin git@github.com:<owner>/<repo>.git\n";
            } else if (lo.find("repository not found") != std::string::npos) {
                log::err(step + ": remote repository not found (" + remote_url + ")");
                std::cerr << "    Either the repo doesn't exist yet, or your credentials lack any access.\n";
                std::cerr << "    Create it on GitHub first, then retry.\n";
            } else if (lo.find("could not resolve host") != std::string::npos ||
                       lo.find("could not connect") != std::string::npos) {
                log::err(step + ": network unreachable — check connectivity and try again");
            } else if (lo.find("non-fast-forward") != std::string::npos ||
                       lo.find("rejected") != std::string::npos) {
                log::err(step + ": branch is behind origin");
                std::cerr << "    Someone else pushed since you last pulled. Run:\n";
                std::cerr << "      git pull --rebase && quirk release\n";
            } else {
                log::err(step + " failed — see git output above");
            }
            std::cerr << "    (Quirk publishes via plain `git push` — there's no central registry.)\n";
        };

        auto [rc1, out1] = run_capture(push_pfx + " push " + push_target + " HEAD");
        if (rc1 != 0) {
            diagnose(out1, "`git push`");
            std::cerr << "\n    Local tag `" << tag << "` was created. After fixing the issue:\n";
            std::cerr << "      git push origin " << tag << "\n";
            return 1;
        }
        auto [rc2, out2] = run_capture(push_pfx + " push " + push_target + " " + tag);
        if (rc2 != 0) {
            diagnose(out2, "`git push origin " + tag + "`");
            std::cerr << "\n    The commit was pushed; only the tag is pending.\n";
            return 1;
        }
        std::cout << "  ✓ pushed " << tag << " to origin\n";
    } else {
        std::cout << "  (skipped push — run `git push origin " << tag << "` when ready)\n";
    }

    std::cout << "\nReleased " << m.name << " " << tag << ".\n";
    if (!m.repository.empty()) {
        std::cout << "  Install with: quirk pkg install " << m.name << "@" << tag << "\n";
    }
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk bump-compiler patch|minor|major [--commit] [--tag] [--push]`
//
// Edits the `QUIRK_VERSION` constant in src/PackageManager.hpp in place.
// The compiler itself doesn't have a `quirk.toml`, so `quirk release`
// doesn't apply; this command is the canonical path to roll a new
// compiler version. Locates the source tree by walking up from the
// running binary (`<root>/bin/quirk` → `<root>/src/PackageManager.hpp`),
// so it always edits the source the running binary was built from.
// Doesn't rebuild — that's an explicit `make` step the user runs after.
// ─────────────────────────────────────────────────────────────────────────

static int cmd_bump_compiler(const std::vector<std::string>& args) {
    std::string bumpPart;
    bool commit = false, tag = false, push = false;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        if (a == "--help" || a == "-h") {
            std::cout <<
                "quirk bump-compiler <patch|minor|major> [--commit] [--tag] [--push]\n"
                "    Bump the QUIRK_VERSION constant in src/PackageManager.hpp.\n"
                "    The compiler doesn't have a quirk.toml, so `quirk release`\n"
                "    doesn't apply — this is the dedicated path.\n"
                "    --commit   `git add` + commit the version bump (and CHANGELOG.md if present)\n"
                "    --tag      annotated git tag `vX.Y.Z` (implies --commit)\n"
                "    --push     push the commit and tag to origin (implies --tag)\n"
                "    Always print the rebuild reminder; never rebuilds for you.\n";
            return 0;
        }
        if (a == "--commit") commit = true;
        else if (a == "--tag") { tag = true; commit = true; }
        else if (a == "--push") { push = true; tag = true; commit = true; }
        else if (bumpPart.empty()) bumpPart = a;
        else {
            log::err("bump-compiler: unknown flag '" + a + "'");
            return 1;
        }
    }
    if (bumpPart != "patch" && bumpPart != "minor" && bumpPart != "major") {
        log::err("bump-compiler: first argument must be patch | minor | major");
        return 1;
    }

    // Locate src/PackageManager.hpp by walking up from the binary path.
    // The binary lives at <root>/bin/quirk; the source is <root>/src/...
    std::string exe = self_binary();
    if (exe.empty() || exe == "quirk") {
        log::err("bump-compiler: can't locate the running quirk binary");
        return 1;
    }
    fs::path src_path;
    fs::path root = fs::path(exe).parent_path();
    for (int up = 0; up < 6 && !root.empty(); up++) {
        fs::path candidate = root / "src" / "PackageManager.hpp";
        if (fs::exists(candidate)) { src_path = candidate; break; }
        root = root.parent_path();
    }
    if (src_path.empty()) {
        log::err("bump-compiler: couldn't find src/PackageManager.hpp near "
                 + exe);
        std::cerr << "    " << log::dim("(this command needs to run from a built-from-source compiler)") << "\n";
        return 1;
    }

    // Read the file, find the version line, extract + replace.
    std::ifstream in(src_path);
    std::string content((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
    in.close();

    std::regex re(R"((QUIRK_VERSION\s*=\s*)\"(\d+\.\d+\.\d+)\")");
    std::smatch m;
    if (!std::regex_search(content, m, re)) {
        log::err("bump-compiler: couldn't locate the `QUIRK_VERSION = \"X.Y.Z\"` line in "
                 + src_path.string());
        return 1;
    }
    std::string oldVersion = m[2];
    std::string newVersion = bump_version(oldVersion, bumpPart);
    std::string replaced = std::regex_replace(content, re,
        m[1].str() + "\"" + newVersion + "\"",
        std::regex_constants::format_first_only);

    {
        std::ofstream out(src_path);
        if (!out) { log::err("bump-compiler: can't write " + src_path.string()); return 1; }
        out << replaced;
    }

    log::ok("bumped " + oldVersion + " → " + newVersion + "  (" + src_path.string() + ")");
    std::cout << "  " << log::dim("rebuild with `make` from " + src_path.parent_path().parent_path().string()) << "\n";

    if (!commit) return 0;

    // git ops run in the source tree's root.
    fs::path compiler_root = src_path.parent_path().parent_path();
    fs::path repo_root = compiler_root;
    // Walk further up if `.git` lives at a parent (compiler is in a subdir).
    for (int up = 0; up < 4 && !repo_root.empty(); up++) {
        if (fs::is_directory(repo_root / ".git")) break;
        repo_root = repo_root.parent_path();
    }
    if (!fs::is_directory(repo_root / ".git")) {
        log::warn("--commit requested but no .git found near " + compiler_root.string());
        return 1;
    }

    // Stage the version bump (and CHANGELOG.md if it exists alongside).
    fs::path rel_hpp  = fs::relative(src_path, repo_root);
    fs::path changelog = compiler_root / "CHANGELOG.md";
    std::string add_cmd = "git -C \"" + repo_root.string() + "\" add \""
                        + rel_hpp.string() + "\"";
    if (fs::exists(changelog)) {
        fs::path rel_cl = fs::relative(changelog, repo_root);
        add_cmd += " \"" + rel_cl.string() + "\"";
    }
    add_cmd += " 2>&1";
    if (qplat::run_shell(add_cmd.c_str()) != 0) {
        log::err("git add failed");
        return 1;
    }
    std::string commit_cmd = "git -C \"" + repo_root.string() + "\" commit -m \"release v"
                           + newVersion + "\" 2>&1";
    if (qplat::run_shell(commit_cmd.c_str()) != 0) {
        log::err("git commit failed (nothing to commit?)");
        return 1;
    }
    log::ok("committed `release v" + newVersion + "`");

    if (!tag) return 0;
    std::string tag_cmd = "git -C \"" + repo_root.string() + "\" tag -a v"
                        + newVersion + " -m \"Quirk " + newVersion + "\" 2>&1";
    if (qplat::run_shell(tag_cmd.c_str()) != 0) {
        log::err("git tag failed");
        return 1;
    }
    log::ok("tagged v" + newVersion);

    if (!push) return 0;
    std::string push_cmd = "git -C \"" + repo_root.string() + "\" push && git -C \"" + repo_root.string() + "\" push origin v"
                         + newVersion + " 2>&1";
    if (qplat::run_shell(push_cmd.c_str()) != 0) {
        log::err("git push failed");
        return 1;
    }
    log::ok("pushed v" + newVersion + " to origin");
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk compiler {install <vX.Y.Z> | update | list | version}`
//
// User-facing self-management of the compiler binary. `install` /
// `update` fetch the release tarball directly (quirk_fetch_compiler_release)
// so every step is reported; the install.sh one-liner covers first installs.
//
//   quirk compiler version       — print current QUIRK_VERSION
//   quirk compiler list          — show available `vX.Y.Z` releases on GitHub
//   quirk compiler install vA.B.C — replace this binary with version A.B.C
//   quirk compiler update         — replace this binary with the latest tag
//
// Note: `install` / `update` download the release tarball themselves
// (same layout as install.sh, which stays the first-install path),
// verify its sha256 and unpack into INSTALL_DIR (defaults to ~/.quirk). The
// command does NOT mutate a quirk binary that lives elsewhere (e.g. a
// system /usr/local install) — that's by design; system installs should
// be managed by the package manager that owns them.
// ─────────────────────────────────────────────────────────────────────────

static const char* QUIRK_RELEASES_API_URL =
    "https://api.github.com/repos/AlexVachon/quirk/releases?per_page=15";   // ~1 MB: each release lists ~30 stdlib assets
static const char* QUIRK_RELEASE_DOWNLOAD_URL =
    "https://github.com/AlexVachon/quirk/releases/download/";

// Release tarball suffix for this machine ("linux-x86_64", "darwin-arm64"),
// or "" when no prebuilt compiler ships for it (`why` says so).
inline std::string quirk_release_platform(std::string* why) {
#ifdef _WIN32
    std::string os = "Windows", arch = qplat::native_arch();
#else
    struct utsname u;
    if (uname(&u) != 0) { *why = "couldn't detect the platform"; return ""; }
    std::string os = u.sysname, arch = u.machine;
#endif
    if (os == "Linux" && (arch == "x86_64" || arch == "amd64")) return "linux-x86_64";
    if (os == "Darwin" && (arch == "arm64" || arch == "aarch64")) return "darwin-arm64";
    if (os == "Windows" && arch == "x86_64") return "windows-x86_64";
    *why = "no prebuilt compiler for " + os + " " + arch
         + " — build from source: https://github.com/AlexVachon/quirk#building";
    return "";
}

// sha256 of a file via sha256sum / shasum (whichever exists), "" if neither.
inline std::string quirk_sha256_file(const fs::path& f) {
    // In-process (LLVM's SHA256): no sha256sum / shasum needed, on any OS.
    std::ifstream in(f, std::ios::binary);
    if (!in) return "";
    llvm::SHA256 h;
    char buf[65536];
    while (in.read(buf, sizeof buf) || in.gcount() > 0)
        h.update(llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(buf), (size_t)in.gcount()));
    auto digest = h.final();
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) { out += hex[b >> 4]; out += hex[b & 15]; }
    return out;
}

// Stdlib package → version tag, for a `packages/`-style dir. Versions
// come from the `.version` file `make bootstrap-stdlib` writes into each
// package; a package without one maps to "" (pre-7.2 installs).
inline std::map<std::string, std::string> quirk_stdlib_versions(const fs::path& dir) {
    std::map<std::string, std::string> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_directory()) continue;
        std::string name = e.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        std::string ver;
        std::ifstream in(e.path() / ".version");
        in >> ver;
        out[name] = ver;
    }
    return out;
}

// Where compiler releases download from, ending in `/`.
// QUIRK_RELEASE_URL points at a mirror (or a local `file://` dir in tests).
inline std::string quirk_release_base() {
    const char* base = std::getenv("QUIRK_RELEASE_URL");
    return (base && *base) ? std::string(base) + "/" : QUIRK_RELEASE_DOWNLOAD_URL;
}

// Since 7.3.0 each release also publishes every stdlib package as its
// own asset (`stdlib-<name>-<ver>.tar.gz`) plus a `stdlib.lock` listing
// `<name> <tag> <bytes> <sha256>` per line. Download each one with its
// own progress bar into `stagePkg`, replacing the copy bundled in the
// compiler tarball. The bundle stays the fallback: for older releases
// (no lock), or when any package fails, it's used as-is and this
// returns false. `before` (the stdlib being replaced) marks changes.
//
// Like pip's "Requirement already satisfied", a package that's already
// installed at the same version from the same asset (its `.sha256`,
// written below, matches the lock) isn't downloaded again: the copy in
// `installed` is reused. A typical update then fetches only the compiler
// tarball and whatever packages changed.
inline bool quirk_fetch_stdlib_assets(const std::string& tag, const fs::path& work,
                                      const fs::path& stagePkg, const fs::path& installed,
                                      const std::map<std::string, std::string>& before) {
    std::string base = quirk_release_base() + tag + "/";
    fs::path lock = work / "stdlib.lock";
    if (!net::download(base + "stdlib.lock", lock).ok) {
        log::note("stdlib: using the " + std::to_string(quirk_stdlib_versions(stagePkg).size())
                  + " packages bundled with " + tag);
        return false;
    }
    auto bare = [](const std::string& t) {
        return (!t.empty() && t[0] == 'v') ? t.substr(1) : t;
    };
    fs::path dest = work / "stdlib";
    std::error_code ec;
    fs::create_directories(dest, ec);
    struct Entry { std::string name, ver, sha; fs::path tarball; };
    std::vector<Entry> entries;
    int reused = 0;
    std::vector<net::Item> items;
    std::vector<std::pair<std::string, std::string>> labels;
    std::ifstream in(lock);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string name, ver, sha;
        long long size = -1;
        if (line.empty() || line[0] == '#' || !(ls >> name >> ver >> size >> sha)) continue;
        std::string file = "stdlib-" + name + "-" + bare(ver) + ".tar.gz";
        // `typing (1.15.2)`; `typing (1.15.1 → 1.15.2)` when it changed;
        // `uuid (1.0.0, new)`. (plain for width, display) for wrap_list.
        std::string inner = bare(ver), shown = bare(ver);
        auto it = before.find(name);
        if (it == before.end() && !before.empty()) {
            inner += ", new";
            shown += ", " + log::bold("new");
        } else if (it != before.end() && !it->second.empty() && it->second != ver) {
            inner = bare(it->second) + " → " + bare(ver);
            shown = bare(it->second) + " → " + log::bold(bare(ver));
        }
        std::pair<std::string, std::string> label{name + " (" + inner + ")", name + " (" + shown + ")"};
        auto read1 = [](const fs::path& f) {
            std::ifstream in(f);
            std::string v; in >> v;
            return v;
        };
        fs::path have = installed / name;
        if (!installed.empty() && read1(have / ".version") == ver && read1(have / ".sha256") == sha) {
            fs::copy(have, dest / name, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            if (!ec) { reused++; continue; }
            ec.clear();
            fs::remove_all(dest / name, ec);
        }
        entries.push_back({name, ver, sha, work / file});
        items.push_back({base + file, work / file, "", size});
        labels.push_back(label);
    }
    // The rest in one concurrent batch under one line and one bar:
    // they're a few kB each, so the cost is round trips, not bandwidth.
    std::vector<net::Result> got = items.empty() ? std::vector<net::Result>{}
                                 : net::download_many(items, true, net::wrap_list(labels));
    int count = reused;
    for (size_t i = 0; i < entries.size(); i++) {
        const Entry& e = entries[i];
        std::string why = !got[i].ok ? net::describe(got[i])
                        : quirk_sha256_file(e.tarball) != e.sha ? "checksum mismatch" : "";
        if (why.empty()) {
            std::string tar = qplat::tar_cmd() + " -xzf \"" + e.tarball.string() + "\" -C \"" + dest.string() + "\"";
            if (qplat::run_shell(tar.c_str()) != 0 || !fs::is_directory(dest / e.name)) why = "couldn't unpack";
        }
        if (!why.empty()) {
            // Only this package falls back to the copy bundled in the
            // compiler tarball (same content; no .sha256, so the next
            // update re-downloads just this one). The others keep the
            // assets that downloaded and verified.
            fs::remove_all(dest / e.name, ec);
            ec.clear();
            fs::copy(stagePkg / e.name, dest / e.name,
                     fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            if (ec || !fs::is_directory(dest / e.name)) {
                log::warn(e.name + ": " + why + " — using the stdlib bundled with " + tag);
                return false;
            }
            log::warn(e.name + ": " + why + " — installed the copy bundled with " + tag);
            count++;
            continue;
        }
        std::ofstream(dest / e.name / ".sha256") << e.sha << "\n";
        count++;
    }
    if (reused > 0)
        log::step("Up to date", std::to_string(reused) + " stdlib package" + (reused == 1 ? "" : "s")
                  + log::dim(" (same version and checksum — not downloaded)"));
    if (count == 0) return false;
    fs::remove_all(stagePkg, ec);
    fs::rename(dest, stagePkg, ec);
    return !ec;
}

inline long long quirk_release_asset_size(const std::string& name);

// The compiler binary's file name in a release's / install's bin/.
inline const char* quirk_bin_name() {
#ifdef _WIN32
    return "quirk.exe";
#else
    return "quirk";
#endif
}

// Remove `p` (file or directory). On Windows a running .exe or a loaded
// .dll can't be deleted but can be renamed: those are set aside as
// `<name>.old` (the next update deletes them) so a new copy can take
// the name.
inline void quirk_remove_or_set_aside(const fs::path& p) {
    std::error_code ec;
    fs::remove_all(p, ec);
#ifdef _WIN32
    if (!fs::exists(p, ec)) return;
    if (fs::is_directory(p, ec)) {
        std::vector<fs::path> kids;
        for (auto& e : fs::directory_iterator(p, ec)) kids.push_back(e.path());
        for (auto& k : kids) quirk_remove_or_set_aside(k);
        fs::remove(p, ec);   // fails while set-aside files remain; fine
        return;
    }
    if (p.extension() == ".old") return;          // still in use from last time
    fs::path aside = p; aside += ".old";
    fs::remove(aside, ec);
    fs::rename(p, aside, ec);
#endif
}

// Download, verify and unpack compiler release `tag` under `work`.
// Returns the unpacked `quirk-<ver>-<platform>/` directory (flat
// `bin/` + `packages/` layout), or "" after logging why it failed.
inline fs::path quirk_fetch_compiler_release(const std::string& tag, const fs::path& work) {
    std::string why;
    std::string plat = quirk_release_platform(&why);
    if (plat.empty()) { log::err(why); return {}; }
    std::string ver = (!tag.empty() && tag[0] == 'v') ? tag.substr(1) : tag;
    std::string pkg = "quirk-" + ver + "-" + plat;
    std::string url = quirk_release_base() + tag + "/" + pkg + ".tar.gz";
    fs::path tarball = work / (pkg + ".tar.gz");

    // Tarball + checksum sidecar in one batch (one connection, no HEAD
    // when the releases listing already gave the size).
    fs::path sidecar = work / (pkg + ".tar.gz.sha256");
    auto got = net::download_many({{url, tarball, pkg + ".tar.gz", quirk_release_asset_size(pkg + ".tar.gz")},
                                   {url + ".sha256", sidecar, "", -2}});
    net::Result r = got[0], sr = got[1];
    if (!r.ok) {
        log::err("download failed: " + net::describe(r));
        if (r.http == 404)
            std::cerr << "    " << log::dim("release " + tag + " has no " + plat
                + " build (yet?) — `quirk compiler list` shows published releases; "
                  "a just-tagged release takes a few minutes to build") << "\n";
        std::cerr << "    " << log::dim(url) << "\n";
        return {};
    }

    // The release publishes a `.sha256` sidecar; a mismatch means a
    // corrupted or tampered download. Older releases may lack one.
    if (sr.ok) {
        std::ifstream in(sidecar);
        std::string expected; in >> expected;
        std::string actual = quirk_sha256_file(tarball);
        if (actual.empty()) {
            log::warn("no sha256sum / shasum on PATH — checksum not verified");
        } else if (actual != expected) {
            log::err("checksum mismatch for " + pkg + ".tar.gz");
            std::cerr << "    " << log::dim("expected " + expected) << "\n"
                      << "    " << log::dim("got      " + actual) << "\n";
            return {};
        } else {
            log::step("Verified", "sha256 " + log::dim(actual.substr(0, 16) + "…"));
        }
    } else {
        log::warn("no checksum published for " + tag + " — not verified");
    }

    log::step("Unpacking", pkg + ".tar.gz");
    std::string tar = qplat::tar_cmd() + " -xzf \"" + tarball.string() + "\" -C \"" + work.string() + "\"";
    if (qplat::run_shell(tar.c_str()) != 0 || !fs::exists(work / pkg / "bin" / quirk_bin_name())) {
        log::err("couldn't unpack " + pkg + ".tar.gz");
        return {};
    }
    return work / pkg;
}

// Find the newest published VSCode extension (.vsix) and install it with
// `$CODE_CMD` (default `code`). Best-effort: failures only warn.
inline void quirk_install_vscode_extension(const fs::path& work) {
    const char* cc = std::getenv("CODE_CMD");
    std::string code = (cc && *cc) ? cc : "code";
    if (!qplat::have_command(code)) {
        log::warn("'" + code + "' is not on PATH — skipping the VSCode extension "
                  "(set CODE_CMD=codium / cursor / … for another editor)");
        return;
    }
    // The first .vsix asset URL in the releases API answer (no grep / head).
    std::string json, vsixUrl;
    net::run_curl({"-fsSL", QUIRK_RELEASES_API_URL}, &json);
    {
        std::smatch m;
        static const std::regex vsixRe(R"(https://[^"]+\.vsix)");
        if (std::regex_search(json, m, vsixRe)) vsixUrl = m.str(0);
    }
    while (!vsixUrl.empty() && std::isspace((unsigned char)vsixUrl.back())) vsixUrl.pop_back();
    if (vsixUrl.empty()) { log::warn("no published Quirk VSCode extension found — skipping"); return; }
    fs::path vsix = work / fs::path(vsixUrl).filename();
    net::Result r = net::download(vsixUrl, vsix, vsix.filename().string());
    if (!r.ok) { log::warn("extension download failed: " + net::describe(r)); return; }
    log::step("Installing", "VSCode extension into '" + code + "'");
    if (qplat::run_shell(("\"" + code + "\" --install-extension \"" + vsix.string() + "\" >/dev/null")) != 0)
        log::warn("extension install failed — install it manually: " + code
                  + " --install-extension " + vsixUrl);
    else
        log::ok("VSCode extension installed");
}


// ─────────────────────────────────────────────────────────────────────────
// Update check — at most once per 24h, prints a one-line notice when a
// newer release is on GitHub. Cargo / rustup / npm all do this; for a
// young language it's the difference between users staying current and
// drifting onto bug-fixed releases they never heard about.
//
// Behavior:
//   - First call refreshes the cache by hitting the releases API (with a
//     short curl --max-time so it never blocks a CLI for long).
//   - Subsequent calls within 24h reuse the cache (no network).
//   - Notice prints once per CHECK_INTERVAL on a TTY; CI / piped output
//     stays clean.
//   - QUIRK_NO_UPDATE_CHECK=1 disables entirely (CI default).
//   - Running from a source-tree dev build is detected via a sibling
//     `.git` dir and skipped — version drift in dev is expected.
//
// Cache lives at `~/.quirk/update-check.json` (same dir as auth.json).
// ─────────────────────────────────────────────────────────────────────────

inline fs::path quirk_update_cache_file() {
    const char* home = qplat::home_env();
    if (!home || !*home) return {};
    return fs::path(home) / ".quirk" / "update-check.json";
}

// Compare two SemVer strings of the form "1.0.5". Returns >0 if a>b,
// <0 if a<b, 0 if equal. Tolerates leading `v` on either side.
inline int quirk_compare_versions(const std::string& a_in, const std::string& b_in) {
    auto trim_v = [](const std::string& s) {
        return (!s.empty() && (s[0] == 'v' || s[0] == 'V')) ? s.substr(1) : s;
    };
    std::string a = trim_v(a_in), b = trim_v(b_in);
    auto parts = [](const std::string& s) {
        std::vector<int> out; std::string seg;
        for (char c : s) {
            if (c == '.') { out.push_back(std::atoi(seg.c_str())); seg.clear(); }
            else if (std::isdigit((unsigned char)c)) seg += c;
            else break;  // stop at -pre, +meta, etc.
        }
        if (!seg.empty()) out.push_back(std::atoi(seg.c_str()));
        return out;
    };
    auto pa = parts(a), pb = parts(b);
    for (size_t i = 0; i < std::max(pa.size(), pb.size()); i++) {
        int x = i < pa.size() ? pa[i] : 0;
        int y = i < pb.size() ? pb[i] : 0;
        if (x != y) return x - y;
    }
    // Same X.Y.Z: a pre-release sorts below its release (SemVer), so an
    // rc user is offered `7.4.0` once it ships. Two pre-releases of the
    // same version compare by their suffix text (`rc.1` < `rc.2`).
    auto pre = [](const std::string& s) {
        auto dash = s.find('-');
        return dash == std::string::npos ? std::string() : s.substr(dash + 1);
    };
    std::string xa = pre(a), xb = pre(b);
    if (xa.empty() != xb.empty()) return xa.empty() ? 1 : -1;
    return xa.compare(xb);
}

// True when the running binary lives in a source-tree checkout — i.e. has
// a sibling `.git` somewhere above. Avoids nagging devs who are working
// on the compiler itself.
inline bool quirk_is_dev_build() {
    std::string exe = qpm::self_binary();
    if (exe.empty() || exe == "quirk") return false;
    fs::path p = fs::path(exe).parent_path();
    for (int up = 0; up < 6; up++) {
        if (fs::is_directory(p / ".git")) return true;
        if (p == p.parent_path()) break;
        p = p.parent_path();
    }
    return false;
}

// The system package manager this compiler was installed by ("apt" for the
// .deb, which writes the name to <prefix>/.installed-by beside bin/), or "".
// Such an install is updated by that package manager: `compiler update`
// would put a second, newer copy in ~/.quirk, off PATH, the old one still
// the one run.
inline std::string quirk_installed_by() {
    std::string exe = qpm::self_binary();
    if (exe.empty() || exe == "quirk") return "";
    std::ifstream f(fs::path(exe).parent_path().parent_path() / ".installed-by");
    std::string name;
    if (!(f >> name)) return "";
    return name;
}

// How to update a package-manager install to `tag` (vX.Y.Z), one command a
// line.
inline std::vector<std::string> quirk_package_update_steps(const std::string& tag) {
    std::string v = tag.size() > 1 && tag[0] == 'v' ? tag.substr(1) : tag;
    std::string deb = "quirk_" + v + "_amd64.deb";
    return {
        "curl -fLO https://github.com/AlexVachon/quirk/releases/download/" + tag + "/" + deb,
        "sudo apt install ./" + deb,
    };
}

// The releases-API response from the last quirk_fetch_latest_tag, kept so
// `compiler update` can read asset sizes from it instead of paying another
// round trip per file.
inline std::string& quirk_releases_json() { static std::string body; return body; }

// The newest stable release in a GitHub releases-API response that has a
// build for `platform` uploaded (`quirk-<ver>-<platform>.tar.gz`). A
// release is published as soon as it's tagged but its builds take a few
// minutes, so a newer release still building is skipped and returned in
// `*building` instead. Pre-releases (`v7.4.0-rc.1` — any `-`) are
// skipped: `update` and the daily notice only offer stable releases;
// install an rc explicitly. An empty `platform` skips the build check.
inline std::string quirk_pick_latest_tag(const std::string& body, const std::string& platform,
                                         std::string* building = nullptr) {
    static const std::regex tagRe(R"re("tag_name"\s*:\s*"(v[0-9][^"]*)")re");
    std::vector<std::pair<size_t, std::string>> tags;   // (offset, tag), newest first
    for (auto it = std::sregex_iterator(body.begin(), body.end(), tagRe); it != std::sregex_iterator(); ++it)
        tags.push_back({(size_t)it->position(), (*it)[1].str()});
    for (size_t k = 0; k < tags.size(); k++) {
        const std::string& tag = tags[k].second;
        if (tag.find('-') != std::string::npos) continue;
        if (platform.empty()) return tag;
        // A release's assets follow its tag_name, before the next release's.
        size_t from = tags[k].first, to = k + 1 < tags.size() ? tags[k + 1].first : body.size();
        std::string asset = "\"name\": \"quirk-" + tag.substr(1) + "-" + platform + ".tar.gz\"";
        if (body.find(asset, from) < to) return tag;
        if (building && building->empty()) *building = tag;
    }
    return "";
}

// A newer release that's published but whose build for this platform
// isn't uploaded yet (set by quirk_fetch_latest_tag; "" if none).
inline std::string& quirk_release_building() { static std::string t; return t; }

// Whether the last quirk_fetch_latest_tag failed to get a response at all
// (no network, timeout, rate limit) rather than finding no release.
inline bool& quirk_fetch_failed_network() { static bool f = false; return f; }

// Fetch the latest installable release tag (see quirk_pick_latest_tag).
// `timeout_s`: 3 for the background update notice (a slow network never
// makes Quirk feel laggy); `compiler update` / `check` wait longer — the
// listing is ~1 MB and with 3 s it failed now and then ("couldn't reach
// the GitHub releases API") on a connection that was fine. "" on failure.
inline std::string quirk_fetch_latest_tag(int timeout_s = 3) {
    std::string& body = quirk_releases_json();
    body.clear();
    quirk_release_building().clear();
    quirk_fetch_failed_network() = false;
    if (net::run_curl({"-fsSL", "--max-time", std::to_string(timeout_s), QUIRK_RELEASES_API_URL}, &body) != 0) {
        body.clear();
        quirk_fetch_failed_network() = true;
        return "";
    }
    std::string why;
    return quirk_pick_latest_tag(body, quirk_release_platform(&why), &quirk_release_building());
}

// Size of release asset `name` from the cached releases-API response,
// or -1 when it isn't there (no response yet, or an older listing).
inline long long quirk_release_asset_size(const std::string& name) {
    const std::string& body = quirk_releases_json();
    auto at = body.find("\"name\": \"" + name + "\"");
    if (at == std::string::npos) return -1;
    auto sz = body.find("\"size\":", at);
    return sz == std::string::npos ? -1 : std::atoll(body.c_str() + sz + 7);
}

// Either:
//   - refreshFromNetwork=true  → hit GitHub, update cache file, return tag
//   - refreshFromNetwork=false → return cached tag if fresh (<24h), else ""
// The cache file also tracks `last_shown_at` so the announcement doesn't
// reprint inside the same day even if multiple commands run.
struct QuirkUpdateCache {
    std::string latest_tag;
    std::time_t checked_at  = 0;
    std::time_t last_shown_at = 0;
};

inline QuirkUpdateCache quirk_read_update_cache() {
    QuirkUpdateCache c;
    fs::path f = quirk_update_cache_file();
    if (f.empty() || !fs::exists(f)) return c;
    std::ifstream in(f);
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    c.latest_tag    = quirk_json_str(body, "latest_tag");
    auto a = quirk_json_str(body, "checked_at");
    auto b = quirk_json_str(body, "last_shown_at");
    if (!a.empty()) c.checked_at    = (std::time_t)std::atoll(a.c_str());
    if (!b.empty()) c.last_shown_at = (std::time_t)std::atoll(b.c_str());
    return c;
}

inline void quirk_write_update_cache(const QuirkUpdateCache& c) {
    fs::path f = quirk_update_cache_file();
    if (f.empty()) return;
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    std::ofstream out(f);
    if (!out) return;
    out << "{\n"
        << "  \"latest_tag\":    \"" << c.latest_tag << "\",\n"
        << "  \"checked_at\":    \"" << c.checked_at    << "\",\n"
        << "  \"last_shown_at\": \"" << c.last_shown_at << "\"\n"
        << "}\n";
}

// Show a one-line notice if a newer release exists. Called from main() AFTER
// the subcommand returns, so it doesn't interleave with normal output.
// Silent (and skips the network entirely) when:
//   * QUIRK_NO_UPDATE_CHECK is set
//   * stdout isn't a TTY (CI, pipes, redirects)
//   * we're running from a dev build (sibling .git)
inline void maybe_announce_update() {
    if (std::getenv("QUIRK_NO_UPDATE_CHECK")) return;
    if (!::isatty(STDOUT_FILENO)) return;
    if (quirk_is_dev_build()) return;

    constexpr std::time_t DAY = 24 * 60 * 60;
    std::time_t now = std::time(nullptr);
    QuirkUpdateCache c = quirk_read_update_cache();

    // Refresh from network if cache is stale.
    if (now - c.checked_at > DAY) {
        std::string tag = quirk_fetch_latest_tag();
        if (!tag.empty()) {
            c.latest_tag = tag;
            c.checked_at = now;
            quirk_write_update_cache(c);
        } else {
            // Network unreachable / API rate limit / etc. Silently skip
            // and try again on the next CLI invocation that comes after
            // the cache expires.
            return;
        }
    }

    if (c.latest_tag.empty()) return;
    if (quirk_compare_versions(c.latest_tag, QUIRK_VERSION) <= 0) return;
    if (now - c.last_shown_at < DAY) return;

    // Tell the user, and remember we did so today.
    std::cerr << "\n"
              << log::dim("  ↑ ") << "A new Quirk release is available: "
              << log::bold(QUIRK_VERSION) << " → " << log::bold(c.latest_tag)
              << "\n"
              << (quirk_installed_by().empty()
                    ? log::dim("    run `quirk compiler update` to upgrade, or set "
                               "QUIRK_NO_UPDATE_CHECK=1 to silence this.")
                    : log::dim("    installed with " + quirk_installed_by() + "; to upgrade:"))
              << "\n";
    if (!quirk_installed_by().empty())
        for (const std::string& step : quirk_package_update_steps(c.latest_tag))
            std::cerr << "      " << step << "\n";
    c.last_shown_at = now;
    quirk_write_update_cache(c);
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk auth {login | status | logout}` — GitHub OAuth Device Flow
//
// Lets users publish packages (`quirk release`, eventually `quirk publish`)
// without ever touching SSH keys, deploy keys, or PATs. The flow:
//
//   1. `quirk auth login` POSTs to https://github.com/login/device/code
//      with our OAuth App's client_id and the `repo` scope.
//   2. GitHub returns a `user_code` and `verification_uri`. We print them.
//   3. The user visits the URL, types the 8-char code, clicks Authorize.
//   4. Meanwhile we poll the token endpoint at the cadence GitHub asks for.
//   5. Once granted, we save the token to ~/.quirk/auth.json (chmod 600)
//      and look up the user's login name for the UX.
//
// Subsequent `quirk release` reads the token, wraps it in an inline git
// credential helper, and pushes over HTTPS. Zero further setup.
//
// QUIRK_OAUTH_CLIENT_ID env var overrides the baked-in value — handy for
// dev/testing. The baked-in id is public (OAuth client IDs always are);
// only the user's *token* is sensitive, and that lives in their home dir.
// ─────────────────────────────────────────────────────────────────────────

// Client ID of the "Quirk CLI" GitHub OAuth App (device flow enabled).
static const char* QUIRK_OAUTH_CLIENT_ID_DEFAULT = "Ov23liBexzBzdyuVtPYF";
static const char* QUIRK_DEVICE_CODE_URL = "https://github.com/login/device/code";
static const char* QUIRK_TOKEN_URL       = "https://github.com/login/oauth/access_token";
static const char* QUIRK_USER_API        = "https://api.github.com/user";

inline std::string quirk_oauth_client_id() {
    const char* env = std::getenv("QUIRK_OAUTH_CLIENT_ID");
    if (env && *env) return env;
    return QUIRK_OAUTH_CLIENT_ID_DEFAULT;
}

inline fs::path quirk_auth_file() {
    const char* home = qplat::home_env();
    if (!home || !*home) return {};
    return fs::path(home) / ".quirk" / "auth.json";
}

// Minimal JSON-scalar extractor — pulls the value of "key" out of a flat
// JSON object. Used for our own auth.json (which we write) and GitHub's
// device/token API responses. Returns "" on miss. Good enough for the
// half-dozen scalar fields we touch; not a full parser.
inline std::string quirk_json_str(const std::string& body, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t p = body.find(needle);
    if (p == std::string::npos) return "";
    p = body.find(':', p + needle.size());
    if (p == std::string::npos) return "";
    p++;
    while (p < body.size() && std::isspace((unsigned char)body[p])) p++;
    if (p >= body.size() || body[p] != '"') {
        // Maybe a numeric value — read until comma/brace.
        size_t end = body.find_first_of(",}\n", p);
        if (end == std::string::npos) end = body.size();
        std::string raw = body.substr(p, end - p);
        while (!raw.empty() && std::isspace((unsigned char)raw.back())) raw.pop_back();
        return raw;
    }
    p++;
    std::string out;
    while (p < body.size() && body[p] != '"') {
        if (body[p] == '\\' && p + 1 < body.size()) {
            char c = body[p + 1];
            if (c == 'n')      out += '\n';
            else if (c == 't') out += '\t';
            else if (c == '"') out += '"';
            else if (c == '\\') out += '\\';
            else               out += c;
            p += 2;
        } else {
            out += body[p++];
        }
    }
    return out;
}

// Shell out to curl. Captures stdout, discards stderr (the URLs we hit
// have small, well-defined JSON responses; we don't need progress chatter).
inline std::string quirk_curl(const std::string& cmd) {
    FILE* p = qplat::popen_cmd((cmd + " 2>/dev/null").c_str(), "r");
    if (!p) return "";
    char buf[1024]; std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    pclose(p);
    return out;
}

inline std::string quirk_load_github_token() {
    fs::path af = quirk_auth_file();
    if (af.empty() || !fs::exists(af)) return "";
    std::ifstream f(af);
    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return quirk_json_str(body, "github_token");
}

static int cmd_auth(const std::vector<std::string>& args) {
    auto usage = []() {
        std::cout <<
            "quirk auth <subcommand>\n"
            "  login    Authenticate via GitHub OAuth Device Flow (browser-based)\n"
            "  status   Show who's currently logged in\n"
            "  logout   Forget the saved token\n";
        return 0;
    };
    if (args.empty() || args[0] == "--help" || args[0] == "-h") return usage();
    const std::string& sub = args[0];

    fs::path af = quirk_auth_file();
    if (af.empty()) {
        log::err("auth: $HOME isn't set; can't locate ~/.quirk/auth.json");
        return 1;
    }

    if (sub == "status") {
        std::string tok = quirk_load_github_token();
        if (tok.empty()) {
            std::cout << "Not logged in. Run `quirk auth login` to authenticate.\n";
            return 1;
        }
        std::ifstream f(af);
        std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::string user = quirk_json_str(body, "github_user");
        std::string obtained = quirk_json_str(body, "obtained_at");
        std::cout << "Logged in to github.com as " << (user.empty() ? "?" : user) << "\n";
        if (!obtained.empty()) std::cout << "  (token obtained " << obtained << ")\n";
        std::cout << "  token file: " << af.string() << " (chmod 600)\n";
        return 0;
    }

    if (sub == "logout") {
        if (!fs::exists(af)) {
            std::cout << "Already logged out.\n";
            return 0;
        }
        std::error_code ec;
        fs::remove(af, ec);
        if (ec) { log::err("auth logout: " + ec.message()); return 1; }
        log::ok("Logged out — token forgotten.");
        return 0;
    }

    if (sub == "login") {
        std::string client_id = quirk_oauth_client_id();
        // Step 1 — request a device + user code.
        std::string req = "curl -fsSL -X POST '" + std::string(QUIRK_DEVICE_CODE_URL)
                        + "' -H 'Accept: application/json'"
                        + " -d 'client_id=" + client_id + "&scope=repo'";
        std::string resp = quirk_curl(req);
        std::string device_code      = quirk_json_str(resp, "device_code");
        std::string user_code        = quirk_json_str(resp, "user_code");
        std::string verification_uri = quirk_json_str(resp, "verification_uri");
        std::string interval_s       = quirk_json_str(resp, "interval");
        if (device_code.empty() || user_code.empty()) {
            log::err("auth login: GitHub didn't return a device code");
            std::cerr << "    Response was: " << resp << "\n";
            return 1;
        }
        int interval = interval_s.empty() ? 5 : std::max(1, std::atoi(interval_s.c_str()));

        std::cout << "\n  Visit: " << log::bold(verification_uri) << "\n";
        std::cout << "  Code:  " << log::bold(user_code) << "\n\n";
        std::cout << "  Waiting for authorization (press Ctrl+C to cancel)...\n";

        // Step 2 — poll the token endpoint. GitHub tells us the cadence
        // and may return `slow_down` to bump us up.
        std::string token;
        std::string username;
        int max_attempts = 60; // ~5 min at 5s interval
        for (int i = 0; i < max_attempts; i++) {
            std::this_thread::sleep_for(std::chrono::seconds(interval));
            std::string r2 = quirk_curl(
                "curl -fsSL -X POST '" + std::string(QUIRK_TOKEN_URL) + "'"
                + " -H 'Accept: application/json'"
                + " -d 'client_id=" + client_id
                + "&device_code="    + device_code
                + "&grant_type=urn:ietf:params:oauth:grant-type:device_code'");
            std::string err = quirk_json_str(r2, "error");
            if (err == "authorization_pending") continue;
            if (err == "slow_down") { interval += 5; continue; }
            if (err == "expired_token") {
                log::err("auth login: device code expired — run `quirk auth login` again");
                return 1;
            }
            if (err == "access_denied") {
                log::err("auth login: authorization denied");
                return 1;
            }
            token = quirk_json_str(r2, "access_token");
            if (!token.empty()) break;
            if (!err.empty()) {
                log::err("auth login: GitHub returned error '" + err + "'");
                return 1;
            }
        }
        if (token.empty()) {
            log::err("auth login: timed out waiting for authorization");
            return 1;
        }

        // Step 3 — look up the user's login for the UX.
        std::string ur = quirk_curl(
            "curl -fsSL '" + std::string(QUIRK_USER_API) + "'"
            + " -H 'Authorization: Bearer " + token + "'"
            + " -H 'Accept: application/json'");
        username = quirk_json_str(ur, "login");

        // Step 4 — persist the token. ~/.quirk/ should already exist
        // (install.sh creates it); make sure it does, chmod 700.
        fs::path dir = af.parent_path();
        std::error_code ec;
        fs::create_directories(dir, ec);
#ifndef _WIN32
        ::chmod(dir.c_str(), 0700);
#endif

        // Build a tiny ISO-8601 timestamp without bringing in <chrono> heavyweight.
        std::time_t now = std::time(nullptr);
        char ts[32];
        std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));

        std::ofstream out(af);
        if (!out) { log::err("auth login: can't write " + af.string()); return 1; }
        out << "{\n"
            << "  \"github_token\": \"" << token << "\",\n"
            << "  \"github_user\":  \"" << username << "\",\n"
            << "  \"obtained_at\":  \"" << ts << "\"\n"
            << "}\n";
        out.close();
#ifndef _WIN32
        ::chmod(af.c_str(), 0600);     // Windows: the user profile is already private
#endif

        log::ok("Logged in as " + (username.empty() ? std::string("?") : username));
        std::cout << "  Token saved to " << af.string() << " (chmod 600).\n";
        std::cout << "  You can now `quirk release` without any further setup.\n";
        return 0;
    }

    log::err("auth: unknown subcommand '" + sub + "'");
    return usage();
}

static int cmd_compiler(const std::vector<std::string>& args) {
    auto usage = []() {
        std::cout <<
            "quirk compiler <subcommand> [flags]\n"
            "  version                  Print the currently-running compiler version\n"
            "  check                    Check GitHub for a newer release (bypasses 24h cache)\n"
            "  list                     List `vX.Y.Z` releases available on GitHub\n"
            "  install <vX.Y.Z>         Replace this compiler with the given version\n"
            "  update                   Replace this compiler with the latest release\n"
            "  stdlib                   Show where the bundled stdlib lives (= old `quirk stdlib`)\n"
            "  bump <patch|minor|major> Bump QUIRK_VERSION in src/PackageManager.hpp\n"
            "\n"
            "FLAGS  (apply to `install` / `update`)\n"
            "  --global                 In a venv, target the *global* compiler (default: the venv).\n"
            "                           Outside a venv, has no effect — global is already the target.\n"
            "  --with-extension         Also install the Quirk VSCode extension\n"
            "                           (downloads the latest .vsix from the GitHub Releases page).\n"
            "  --no-extension           Skip the extension prompt (default).\n"
            "  --force                  `update`: reinstall even when already up to date.\n";
        return 0;
    };

    if (args.empty() || args[0] == "--help" || args[0] == "-h") return usage();
    const std::string& sub = args[0];

    if (sub == "version") {
        std::cout << "quirk " << QUIRK_VERSION << "\n";
        return 0;
    }

    if (sub == "check") {
        // Explicit on-demand check — bypass the once-per-day cache so the
        // user gets a fresh answer right now.
        std::string tag = quirk_fetch_latest_tag(30);
        if (tag.empty()) {
            log::err(quirk_fetch_failed_network()
                ? "compiler check: couldn't reach GitHub — try again in a moment"
                : "compiler check: no release has a build for this platform yet");
            return 1;
        }
        // Update cache so the background notice doesn't redundantly fire today.
        QuirkUpdateCache c = quirk_read_update_cache();
        c.latest_tag = tag;
        c.checked_at = std::time(nullptr);
        quirk_write_update_cache(c);

        int cmp = quirk_compare_versions(tag, QUIRK_VERSION);
        std::cout << "Currently running: " << log::bold(QUIRK_VERSION) << "\n";
        std::cout << "Latest on GitHub:  " << log::bold(tag) << "\n\n";
        if (cmp > 0) {
            std::cout << "  ↑ Update available. Run `quirk compiler update` to upgrade.\n";
        } else if (cmp == 0) {
            log::ok("Up to date.");
        } else {
            log::note("You're running newer than the latest published tag — probably a dev build.");
        }
        return 0;
    }

    if (sub == "list") {
        // Curl + grep the tag_name lines for v<digit>... entries. Same
        // filtering install.sh uses for "latest compiler release".
        std::string cmd = std::string("curl -fsSL '") + QUIRK_RELEASES_API_URL
                        + "' 2>/dev/null"
                        + R"SH( | grep -oE '"tag_name"[[:space:]]*:[[:space:]]*"v[0-9][^"]*"')SH"
                        + R"SH( | sed -E 's/.*"tag_name"[[:space:]]*:[[:space:]]*"([^"]+)".*/\1/')SH";
        FILE* p = qplat::popen_cmd(cmd.c_str(), "r");
        if (!p) {
            log::err("compiler list: failed to fetch the GitHub releases list");
            return 1;
        }
        char buf[128];
        bool any = false;
        std::cout << "Available compiler releases (newest first):\n";
        std::string current = std::string("v") + QUIRK_VERSION;
        while (fgets(buf, sizeof(buf), p)) {
            std::string tag(buf);
            while (!tag.empty() && (tag.back() == '\n' || tag.back() == '\r' || tag.back() == ' '))
                tag.pop_back();
            if (tag.empty()) continue;
            std::cout << "  " << tag;
            if (tag == current) std::cout << log::dim("  (current)");
            if (tag.find('-') != std::string::npos)
                std::cout << log::dim("  (pre-release — `quirk compiler install " + tag + "`)");
            std::cout << "\n";
            any = true;
        }
        pclose(p);
        if (!any) {
            log::warn("no releases found — network unreachable or no tags published");
            return 1;
        }
        return 0;
    }

    if (sub == "bump") {
        // Pass through to the existing cmd_bump_compiler.
        std::vector<std::string> rest(args.begin() + 1, args.end());
        return cmd_bump_compiler(rest);
    }

    if (sub == "stdlib") {
        std::vector<std::string> rest(args.begin() + 1, args.end());
        return cmd_stdlib(rest);
    }

    if (sub == "install" || sub == "update") {
        // Argument parsing:
        //   --global              force global install even from inside a venv
        //   --with-extension      also install the VSCode extension
        //   --no-extension        explicit "skip extension" (default)
        //   --force               `update`: reinstall even when up to date
        //   <version>             positional, for `install` only
        // Default target picks itself: inside an active venv we update
        // the *venv* exclusively; outside, the global. Matches Python's
        // pip/python convention — activated env wins.
        bool forceGlobal = false, withExtension = false, force = false;
        std::string version;
        for (size_t i = 1; i < args.size(); i++) {
            const std::string& a = args[i];
            if (a == "--global") forceGlobal = true;
            else if (a == "--with-extension") withExtension = true;
            else if (a == "--no-extension")   withExtension = false;
            else if (a == "--force")          force = true;
            else if (sub == "install") {
                version = a;
                if (!version.empty() && version[0] != 'v') version = "v" + version;
            }
        }
        if (sub == "install" && version.empty()) {
            log::err("compiler install: missing version (e.g. `quirk compiler install v1.0.1`)");
            return 1;
        }

        const bool inVenv      = is_active_venv();
        const bool targetVenv  = inVenv && !forceGlobal;
        const bool targetGlobal = !inVenv || forceGlobal;

        // Installed by apt (the .deb): updated by apt, not into ~/.quirk.
        const std::string installedBy = quirk_installed_by();
        if (targetGlobal && !installedBy.empty() && !std::getenv("INSTALL_DIR")) {
            std::string tag = version;
            if (tag.empty()) {
                tag = quirk_fetch_latest_tag(30);
                int cmp = tag.empty() ? 1 : quirk_compare_versions(tag, QUIRK_VERSION);
                if (cmp <= 0 && !force) {
                    if (cmp == 0) log::ok("quirk " + std::string(QUIRK_VERSION) + " is already the latest release");
                    else log::note("running " + std::string(QUIRK_VERSION) + ", newer than the latest release " + tag);
                    return 0;
                }
            }
            log::err("this quirk was installed with " + installedBy + ": update it with " + installedBy
                     + " (`compiler " + sub + "` would install a second copy in ~/.quirk)");
            if (!tag.empty())
                for (const std::string& step : quirk_package_update_steps(tag))
                    std::cerr << "    " << step << "\n";
            else
                std::cerr << "    " << log::dim("the .deb of each release: https://github.com/AlexVachon/quirk/releases") << "\n";
            std::cerr << "    " << log::dim("(INSTALL_DIR=~/.quirk quirk compiler " + sub
                                         + " installs a copy of your own anyway)") << "\n";
            return 1;
        }

        if (version.empty()) {
            log::step("Checking", "for the latest compiler release");
            version = quirk_fetch_latest_tag(30);
            if (version.empty()) {
                if (quirk_fetch_failed_network()) {
                    log::err("couldn't reach the GitHub releases API");
                    std::cerr << "    " << log::dim("check the connection and try again — GitHub also allows only "
                                                   "60 unauthenticated requests an hour") << "\n";
                    std::cerr << "    " << log::dim("or install a version directly: `quirk compiler install v"
                                                   + std::string(QUIRK_VERSION) + "` (any vX.Y.Z)") << "\n";
                } else {
                    std::string why;
                    log::err("no release has a build for " + quirk_release_platform(&why) + " yet");
                }
                return 1;
            }
            if (!quirk_release_building().empty())
                log::note(quirk_release_building() + " is published but still building — "
                          "it'll be offered once its build is uploaded (usually a few minutes)");
            int cmp = quirk_compare_versions(version, QUIRK_VERSION);
            if (cmp <= 0 && !force) {
                if (cmp == 0) log::ok("quirk " + std::string(QUIRK_VERSION) + " is already the latest release");
                else log::note("running " + std::string(QUIRK_VERSION) + ", newer than the latest release "
                               + version + " (dev build?)");
                std::cout << "    " << log::dim("`--force` reinstalls anyway") << "\n";
                return 0;
            }
            if (cmp == 0) log::note("reinstalling " + version.substr(1));
            else log::note(std::string(QUIRK_VERSION) + " → " + log::bold(version.substr(1)));
        }

        // Download + verify + unpack once into a staging dir, then copy
        // into the target, so a failure halfway can't leave a
        // half-installed toolchain.
        std::string tdirStr = qplat::make_temp_dir("quirk-update-");
        const char* tdir = tdirStr.empty() ? nullptr : tdirStr.c_str();
        if (!tdir) {
            log::err("compiler " + sub + ": couldn't create a staging dir");
            return 1;
        }
        fs::path work = tdir;
        std::error_code ec;
        fs::path stage = quirk_fetch_compiler_release(version, work);
        if (stage.empty()) { fs::remove_all(work, ec); return 1; }
        fs::path stageBin = stage / "bin";
        fs::path stagePkg = stage / "packages";
        // The stdlib being replaced: marks what changed, and unchanged
        // packages are reused from it instead of downloaded.
        fs::path installedPkg;
        {
            const char* idEnv = std::getenv("INSTALL_DIR");
            const char* home  = qplat::home_env();
            const char* qh    = std::getenv("QUIRK_HOME");
            installedPkg = targetVenv && qh
                ? fs::path(qh) / "lib" / "quirk" / "stdlib"
                : ((idEnv && *idEnv) ? fs::path(idEnv) : fs::path(home ? home : ".") / ".quirk") / "packages";
        }
        std::map<std::string, std::string> stdlibBefore = quirk_stdlib_versions(installedPkg);
        quirk_fetch_stdlib_assets(version, work, stagePkg, installedPkg, stdlibBefore);
        const std::map<std::string, std::string> stdlibAfter = quirk_stdlib_versions(stagePkg);
        auto make_exec = [&](const fs::path& f) {
            fs::permissions(f,
                fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec
                                     | fs::perms::others_read | fs::perms::others_exec,
                fs::perm_options::replace, ec);
        };

        if (targetGlobal) {
            // Same layout and replace-on-reinstall as install.sh. `libs/`
            // is removed for pre-1.0.8 installs, where it would shadow
            // `packages/`. Removing `bin/` while this binary runs from it
            // is fine: the running image stays mapped until exit.
            const char* idEnv = std::getenv("INSTALL_DIR");
            const char* home  = qplat::home_env();
            fs::path dir = (idEnv && *idEnv) ? fs::path(idEnv)
                         : fs::path(home ? home : ".") / ".quirk";
            log::step("Installing", "into " + dir.string());
            fs::create_directories(dir, ec);
            for (const char* d : {"bin", "lib", "libs", "packages"}) quirk_remove_or_set_aside(dir / d);
            ec.clear();
            fs::copy(stage, dir, fs::copy_options::recursive | fs::copy_options::copy_symlinks
                               | fs::copy_options::overwrite_existing, ec);
            if (ec) {
                log::err("couldn't copy into " + dir.string() + ": " + ec.message());
                fs::remove_all(work, ec);
                return 1;
            }
            make_exec(dir / "bin" / quirk_bin_name());
        }

        if (targetVenv) {
            const char* envHome = std::getenv("QUIRK_HOME");
            fs::path venvDir = envHome ? fs::path(envHome) : fs::path();
            if (venvDir.empty()) {
                log::err("compiler " + sub + ": active venv has no QUIRK_HOME");
                fs::remove_all(work, ec);
                return 1;
            }
            // The tarball is flat (`bin/quirk`, `packages/<each>/`); the
            // venv uses `bin/quirk` + `lib/quirk/stdlib/<each>/`.
            log::step("Installing", "into venv " + venvDir.string());
            fs::path venvBin  = venvDir / "bin";
            fs::path venvLib  = venvDir / "lib" / "quirk" / "stdlib";
            fs::create_directories(venvBin);
            fs::create_directories(venvLib);

#ifdef _WIN32
            // quirk.exe, runtime.dll / .lib and the DLLs they load.
            std::vector<std::string> binFiles;
            for (auto& e : fs::directory_iterator(stageBin, ec))
                if (e.is_regular_file()) binFiles.push_back(e.path().filename().string());
#else
            std::vector<std::string> binFiles{"quirk", "runtime.so"};
#endif
            for (const std::string& f : binFiles) {
                fs::path src = stageBin / f;
                if (!fs::exists(src, ec)) continue;
                fs::path dst = venvBin / f;
                if (fs::exists(dst, ec) || fs::is_symlink(dst, ec)) quirk_remove_or_set_aside(dst);
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
                if (f == quirk_bin_name()) make_exec(dst);
            }

            int swapped = 0;
            for (auto& entry : fs::directory_iterator(stagePkg, ec)) {
                if (!entry.is_directory()) continue;
                std::string name = entry.path().filename().string();
                if (name.empty() || name[0] == '.') continue;
                fs::path dst = venvLib / name;
                if (fs::exists(dst, ec) || fs::is_symlink(dst, ec)) fs::remove_all(dst, ec);
                fs::copy(entry.path(), dst,
                         fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
                if (!ec) swapped++;
            }
        }

        if (withExtension) quirk_install_vscode_extension(work);
        fs::remove_all(work, ec);

        {
            std::string removed;
            for (auto& [name, ver] : stdlibBefore)
                if (!stdlibAfter.count(name)) removed += (removed.empty() ? "" : ", ") + name;
            if (!removed.empty()) log::step("Removed", removed);
        }
        bool same = quirk_compare_versions(version, QUIRK_VERSION) == 0;
        log::step("Installed", "quirk " + version.substr(1)
                  + log::dim((same ? "" : "  (was " + std::string(QUIRK_VERSION) + ")")
                             + "  · " + std::to_string(stdlibAfter.size()) + " stdlib packages"));
        if (targetVenv) {
            std::cerr << "    " << log::dim(
                "global compiler unchanged (use `quirk compiler "
                + sub + " --global` to also update the global)") << "\n";
        } else if (inVenv && forceGlobal) {
            std::cerr << "    " << log::dim(
                "active venv left unchanged — `deactivate` and re-run "
                "without --global to also bump the venv, or `quirk venv "
                "repair` to sync from the new global.") << "\n";
        }
        return 0;
    }

    log::err("compiler: unknown subcommand '" + sub + "'");
    return usage();
}

// ---------------------- The command table ----------------------
// Every top-level command, once: `quirk help`, tab completion (bash, zsh,
// fish), typo suggestions and the "is this a command?" check all read it,
// so they can't drift apart again. (They were four hand-kept lists: `doc`
// was missing from completion; `explain` / `watch` / `check` from help.)
// Dispatch itself stays the if-chain in `dispatch()`; add a row here too.
struct CliCommand {
    const char* verb;        // what you type; "" = a help continuation line
    const char* usage;       // help column 1
    const char* desc;        // help column 2
    const char* section;     // help heading
    const char* aliases;     // "(alias: …)" in help
    const char* summary;     // completion-menu text when `desc` is per-row
    const char* replacedBy;  // older spelling: works, hidden, prints a hint
    bool hidden;             // works but isn't listed (internal / LSP)
};
static const std::vector<CliCommand>& cli_commands() {
    static const std::vector<CliCommand> t = {
        {"run",        "run [--watch] [<file.qk>] [args...]", "Compile + run a script (--watch: again on every change)",          "RUN CODE", "r",  "", "", false},
        {"",           "",                            "Also: `quirk <file.qk>`",      "RUN CODE", "",   "", "", false},
        {"eval",       "eval \"<code>\"",             "Run a one-liner",                 "RUN CODE", "-c", "", "", false},
        {"module",     "module <name>",               "Invoke a module's main()",        "RUN CODE", "-m", "", "", false},
        {"lsp",        "lsp",                         "The Quirk language server, for an editor (stdin / stdout)", "RUN CODE", "", "", "", false},
        {"test",       "test [<path>...]",            "Run test_* functions in *_test.qk files", "RUN CODE", "t",  "", "", false},
        {"watch",      "watch <file.qk>",          "Run a script again on every save (= run --watch)",   "RUN CODE", "",   "", "", false},
        {"bundle",     "bundle <file.qk> [-o dist]", "A folder to deploy: the app, its runtime, its files (--docker)", "RUN CODE", "", "", "", false},
        {"repl",       "repl",                        "Interactive shell",               "RUN CODE", "",   "", "", false},

        {"new",        "new [--web|--live] <name>",   "Scaffold a new package (--web: a web app; --live: live pages)", "PROJECT", "", "", "", false},
        {"init",       "init",                        "Write a quirk.toml in the current dir",     "PROJECT", "", "", "", false},
        {"venv",       "venv <path>",                 "Create/repair an isolated env",             "PROJECT", "", "", "", false},
        {"env",        "env",                         "Show the active resolution context",        "PROJECT", "", "", "", false},
        {"fmt",        "fmt [--check] [<file>...]",   "Reformat source to canonical style",        "PROJECT", "", "", "", false},
        {"doc",        "doc [--md] <file|dir>...",    "Print docstrings + signatures from source", "PROJECT", "", "", "", false},
        {"check",      "check [<file.qk>]",        "Type-check a file, or validate quirk.toml", "PROJECT", "", "", "", false},
        {"sync",       "sync",                        "Bootstrap from a clone (venv + install)",   "PROJECT", "", "", "", false},

        {"install",    "install [<spec>...]",         "Install dependencies",            "PACKAGES", "i, add", "", "", false},
        {"upgrade",    "upgrade [<pkg>...]",          "Bump to latest versions",         "PACKAGES", "up",     "", "", false},
        {"remove",     "remove <pkg>[@<ver>] ...",    "Uninstall",                       "PACKAGES", "rm",     "", "", false},
        {"list",       "list",                        "List installed packages",         "PACKAGES", "ls",     "", "", false},
        {"search",     "search [<term>...]",          "Find packages in the registry",   "PACKAGES", "",       "", "", false},
        {"show",       "show <pkg>",                  "Package info, latest version, README", "PACKAGES", "",  "", "", false},
        {"deps",       "deps",                        "Print deps in installable form",  "PACKAGES", "",       "", "", false},
        {"cache",      "cache <subcommand>",          "Cross-project version cache",     "PACKAGES", "",       "", "", false},
        {"registry",   "registry <subcommand>",       "Name → URL mappings",             "PACKAGES", "",       "", "", false},

        {"auth",       "auth login",                  "Authenticate via GitHub device flow", "PUBLISHING", "", "GitHub auth for publishing packages", "", false},
        {"",           "auth status / auth logout",   "Inspect or forget the stored token",  "PUBLISHING", "", "", "", false},
        {"release",    "release [--bump <part>]",     "Validate + tag + push the current package", "PUBLISHING", "", "", "", false},
        {"register",   "register [<alias>]",          "Make this package installable by name",     "PUBLISHING", "", "", "", false},
        {"versions",   "versions <name>",             "List every published tag of a package",     "PUBLISHING", "", "", "", false},
        {"audit",      "audit",                       "Scan installed packages for advisories",    "PUBLISHING", "", "", "", false},

        {"compiler",   "compiler version",            "Print the running compiler version", "COMPILER (self-management)", "", "Manage the compiler itself (update, install, list…)", "", false},
        {"",           "compiler check",              "Check GitHub for a newer release",   "COMPILER (self-management)", "", "", "", false},
        {"",           "compiler update",             "Replace this compiler with the latest", "COMPILER (self-management)", "", "", "", false},
        {"",           "compiler install <vX.Y.Z>",   "Install a specific version",         "COMPILER (self-management)", "", "", "", false},
        {"",           "compiler list",               "List available releases",            "COMPILER (self-management)", "", "", "", false},
        {"",           "compiler stdlib",             "List the bundled stdlib + versions", "COMPILER (self-management)", "", "", "", false},
        {"",           "compiler bump <part>",        "Bump QUIRK_VERSION (compiler maintainers)", "COMPILER (self-management)", "", "", "", false},

        {"help",       "help [<command>]",            "Per-command help",                "MISC", "h, --help", "", "", false},
        {"explain",    "explain <code>",              "Explain a diagnostic (e.g. Q0209)", "MISC", "",        "", "", false},
        {"completion", "completion <bash|zsh|fish>",  "Emit shell tab-completion script", "MISC", "",         "", "", false},
        {"version",    "version",                     "Print the compiler version",      "MISC", "--version", "", "", false},

        // Older spellings: still work, aren't suggested, print a hint.
        {"packages",      "", "", "", "", "", "list",            false},
        {"stdlib",        "", "", "", "", "", "compiler stdlib", false},
        {"bump-compiler", "", "", "", "", "", "compiler bump",   false},
        {"script",        "", "", "", "", "", "run <name>",      false},
        // Work, but aren't for everyday use.
        {"pkg",           "", "", "", "", "", "",                true},   // `quirk pkg <verb>` ≡ `quirk <verb>`
        {"resolve",       "", "", "", "", "", "",                true},   // module → file, for the LSP
    };
    return t;
}

// The verbs to offer (completion, typo suggestions): listed commands only.
static std::vector<std::string> cli_listed_verbs() {
    std::vector<std::string> out;
    for (const auto& c : cli_commands())
        if (*c.verb && !c.hidden && !*c.replacedBy) out.push_back(c.verb);
    return out;
}

static const CliCommand* cli_find(const std::string& verb) {
    for (const auto& c : cli_commands())
        if (verb == c.verb && *c.verb) return &c;
    return nullptr;
}

// ─────────────────────────────────────────────────────────────────────────
// `quirk completion <bash|zsh|fish>` — emit a shell completion script
// to stdout. Install via:
//     echo 'source <(quirk completion bash)' >> ~/.bashrc
//     echo 'source <(quirk completion zsh)'  >> ~/.zshrc
//     quirk completion fish > ~/.config/fish/completions/quirk.fish
//
// Verb list lives in the emitted script so tab-completion stays fast
// (no subprocess on every keystroke). Re-run the install line after any
// `bump-compiler` to pick up new verbs.
// ─────────────────────────────────────────────────────────────────────────

static int cmd_completion(const std::vector<std::string>& args) {
    std::string shell = args.empty() ? "" : args[0];
    if (shell == "--help" || shell == "-h" || shell.empty()) {
        std::cout <<
            "quirk completion <bash|zsh|fish>\n"
            "    Emit a shell completion script on stdout.\n"
            "    Install:\n"
            "      bash: echo 'source <(quirk completion bash)' >> ~/.bashrc\n"
            "      zsh:  echo 'source <(quirk completion zsh)'  >> ~/.zshrc\n"
            "      fish: quirk completion fish > ~/.config/fish/completions/quirk.fish\n";
        return shell.empty() ? 1 : 0;
    }

    std::string verbs;
    for (const auto& v : cli_listed_verbs()) verbs += (verbs.empty() ? "" : " ") + v;

    if (shell == "bash" || shell == "zsh") {
        // Zsh: front the bash script with bashcompinit so `complete -F`
        // works. The completion logic itself is identical.
        if (shell == "zsh") {
            std::cout <<
                "# Quirk completion for zsh — runs the bash script under bashcompinit.\n"
                "autoload -U +X compinit && compinit\n"
                "autoload -U +X bashcompinit && bashcompinit\n";
        }
        std::cout << R"BASH(# .qk / .quirk files plus directories to descend into. `complete -o filenames`
# makes readline append `/` (not a space) to a directory match.
_quirk_files() {
    local IFS=$'\n'
    COMPREPLY+=($(compgen -f -X '!*.qk' -- "$cur"))
    COMPREPLY+=($(compgen -f -X '!*.quirk' -- "$cur"))
    COMPREPLY+=($(compgen -d -- "$cur"))
}

_quirk_complete() {
    local cur prev verbs
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"

    # Top-level verbs (generated from PackageManager.hpp's cli_commands()).
    verbs=")BASH" << verbs << R"BASH("

    # First word: a command, or a script path (`quirk app.quirk` runs it).
    # Files only when no command matches what's typed, or it's a path —
    # so `quirk r<TAB>` lists commands, `quirk ex<TAB>` finds examples/.
    if [ "$COMP_CWORD" -eq 1 ]; then
        COMPREPLY=($(compgen -W "$verbs" -- "$cur"))
        if [ ${#COMPREPLY[@]} -eq 0 ] || [[ "$cur" == */* ]]; then
            COMPREPLY=()
            _quirk_files
        fi
        return
    fi

    # Dispatch on the verb for smarter per-command completion.
    case "${COMP_WORDS[1]}" in
        run|fmt|test|watch|check|doc)
            _quirk_files
            ;;
        bump-compiler)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "patch minor major" -- "$cur"))
            else
                COMPREPLY=($(compgen -W "--commit --tag --push --help" -- "$cur"))
            fi
            ;;
        release)
            if [ "$prev" = "--bump" ]; then
                COMPREPLY=($(compgen -W "patch minor major" -- "$cur"))
            else
                COMPREPLY=($(compgen -W "--bump --no-push --help" -- "$cur"))
            fi
            ;;
        venv)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "new repair info list" -- "$cur"))
            else
                COMPREPLY=($(compgen -d -- "$cur"))
            fi
            ;;
        completion)
            COMPREPLY=($(compgen -W "bash zsh fish" -- "$cur"))
            ;;
        compiler)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "version check list install update" -- "$cur"))
            fi
            ;;
        auth)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "login status logout" -- "$cur"))
            fi
            ;;
        cache)
            COMPREPLY=($(compgen -W "list clear show" -- "$cur"))
            ;;
        registry)
            COMPREPLY=($(compgen -W "list add remove use" -- "$cur"))
            ;;
        pkg)
            COMPREPLY=($(compgen -W "install upgrade remove list show check release audit register versions" -- "$cur"))
            ;;
        init|new)
            COMPREPLY=($(compgen -d -- "$cur"))
            ;;
        eval|module)
            COMPREPLY=($(compgen -W "--help" -- "$cur"))
            ;;
        *)
            COMPREPLY=($(compgen -W "--help -h" -- "$cur"))
            ;;
    esac
}
complete -o filenames -F _quirk_complete quirk
)BASH";
        return 0;
    }

    if (shell == "fish") {
        std::cout << R"FISH(# Quirk completion for fish — drop this in
# ~/.config/fish/completions/quirk.fish

# Helper: true if the command line has no subcommand yet.
function __quirk_needs_verb
    set -l cmd (commandline -opc)
    test (count $cmd) -le 1
end

# Helper: true if the first subcommand equals $argv[1].
function __quirk_verb_is
    set -l cmd (commandline -opc)
    test (count $cmd) -ge 2; and test "$cmd[2]" = "$argv[1]"
end

# Top-level verbs (generated from PackageManager.hpp's cli_commands()).
)FISH";
        for (const auto& c : cli_commands()) {
            if (!*c.verb || c.hidden || *c.replacedBy) continue;
            std::string d = *c.summary ? c.summary : c.desc;
            for (size_t i = 0; (i = d.find('\'', i)) != std::string::npos; i += 2) d.replace(i, 1, "\\'");
            std::cout << "complete -c quirk -n __quirk_needs_verb -a '" << c.verb << "' -d '" << d << "'\n";
        }
        std::cout << R"FISH(

# Per-verb completions.
complete -c quirk -n '__quirk_verb_is bump-compiler' -a 'patch minor major'
complete -c quirk -n '__quirk_verb_is bump-compiler' -l commit -d 'Commit the bump'
complete -c quirk -n '__quirk_verb_is bump-compiler' -l tag    -d 'Annotated git tag'
complete -c quirk -n '__quirk_verb_is bump-compiler' -l push   -d 'Push to origin'

complete -c quirk -n '__quirk_verb_is compiler' -a 'version' -d 'Print the running compiler version'
complete -c quirk -n '__quirk_verb_is compiler' -a 'check'   -d 'Check GitHub for a newer release now'
complete -c quirk -n '__quirk_verb_is compiler' -a 'list'    -d 'List available releases on GitHub'
complete -c quirk -n '__quirk_verb_is compiler' -a 'install' -d 'Install a specific version'
complete -c quirk -n '__quirk_verb_is compiler' -a 'update'  -d 'Update to the latest release'

complete -c quirk -n '__quirk_verb_is auth' -a 'login'  -d 'Authenticate via GitHub device flow'
complete -c quirk -n '__quirk_verb_is auth' -a 'status' -d 'Show who is currently logged in'
complete -c quirk -n '__quirk_verb_is auth' -a 'logout' -d 'Forget the saved token'

complete -c quirk -n '__quirk_verb_is venv' -a 'new repair info list'

complete -c quirk -n '__quirk_verb_is completion' -a 'bash zsh fish'

complete -c quirk -n '__quirk_verb_is run' -F -k -a '(__fish_complete_suffix .qk; __fish_complete_suffix .quirk)'
complete -c quirk -n '__quirk_verb_is fmt' -F -k -a '(__fish_complete_suffix .qk; __fish_complete_suffix .quirk)'
complete -c quirk -n '__quirk_verb_is fmt' -l check  -d 'Exit 1 if any file would change'
complete -c quirk -n '__quirk_verb_is fmt' -l stdout -d "Print formatted output, don't modify"
)FISH";
        return 0;
    }

    log::err("completion: unknown shell '" + shell + "' (want bash, zsh, or fish)");
    return 1;
}

// `quirk pkg versions <name>` — list every published version of a package
// by querying its git tags (via `git ls-remote`, cached 24h).
static int cmd_versions(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "versions: need a package name or URL\n";
        return 1;
    }
    std::string spec = args[0];
    bool refresh = false;
    for (size_t i = 1; i < args.size(); i++) {
        if (args[i] == "--refresh") refresh = true;
    }

    // Resolve a bare name through the registry/aliases first.
    std::string url;
    if (spec.find('/') == std::string::npos
        && spec.find("://") == std::string::npos) {
        std::string resolved = registry_lookup(spec);
        if (resolved.empty()) {
            std::cerr << "versions: '" << spec << "' not in registry / aliases\n";
            return 1;
        }
        // Strip any @<default-ref> from the registry entry.
        auto at = resolved.find('@');
        url = (at == std::string::npos) ? resolved : resolved.substr(0, at);
    } else {
        url = spec;
        auto at = url.find('@');
        if (at != std::string::npos) url = url.substr(0, at);
    }

    auto tags = discover_tags(url, refresh);
    if (tags.empty()) {
        std::cout << "No tagged versions for " << url << ".\n";
        std::cout << "  (HEAD of default branch is the only installable target.)\n";
        return 0;
    }
    // Mark cached/active versions.
    std::string pkgName = spec;
    if (pkgName.find('/') != std::string::npos)
        pkgName = pkgName.substr(pkgName.find_last_of('/') + 1);
    auto cached = list_cached_versions(pkgName);
    std::set<std::string> cachedSet(cached.begin(), cached.end());
    std::string active = read_current_version(package_install_dir(), pkgName);

    std::cout << tags.size() << " published version(s) of " << url << ":\n";
    for (auto& t : tags) {
        std::string v = (!t.empty() && t[0] == 'v') ? t.substr(1) : t;
        std::cout << "  " << t;
        if (cachedSet.count(v))    std::cout << "  [cached]";
        if (v == active)           std::cout << "  [active]";
        std::cout << "\n";
    }
    return 0;
}

// Open a pull request adding `<alias> = "<repo>"` to the public registry
// index (a GitHub repo — `quirk-pkg/registry` by default), with the gh
// CLI: clone it, add the line on a `register-<alias>` branch, push it
// (to a fork when you can't push to the registry itself), and open the
// PR. `dryRun` stops before pushing and shows the change instead.
// Returns 0 when the PR was opened (or the entry is already listed).
static int publish_to_registry(const std::string& alias, const std::string& repo, bool dryRun) {
    // https://raw.githubusercontent.com/<owner>/<repo>/<branch>/<path>
    const std::string url = resolve_registry_url();
    const std::string rawPfx = "https://raw.githubusercontent.com/";
    std::vector<std::string> parts;
    if (url.rfind(rawPfx, 0) == 0) {
        std::stringstream ss(url.substr(rawPfx.size()));
        for (std::string part; std::getline(ss, part, '/');) parts.push_back(part);
    }
    if (parts.size() < 4) {
        log::warn("the registry (" + url + ") isn't a GitHub repo — add this line to it by hand:");
        std::cerr << "    " << alias << " = \"" << repo << "\"\n";
        return 1;
    }
    const std::string regRepo = parts[0] + "/" + parts[1], branch = parts[2];
    std::string indexPath;
    for (size_t i = 3; i < parts.size(); i++) indexPath += (i > 3 ? "/" : "") + parts[i];

    if (qplat::run_shell("command -v gh >/dev/null 2>&1") != 0
        || qplat::run_shell("gh auth status >/dev/null 2>&1") != 0) {
        log::warn("publishing needs the GitHub CLI, logged in (`gh auth login`)");
        std::cerr << "    " << log::dim("or open a PR on github.com/" + regRepo + " adding: "
                                        + alias + " = \"" + repo + "\"") << "\n";
        return 1;
    }

    std::string tdirStr = qplat::make_temp_dir("quirk-register-");
    const char* tdir = tdirStr.empty() ? nullptr : tdirStr.c_str();
    if (!tdir) { log::err("register: couldn't create a temp dir"); return 1; }
    const fs::path work = tdir, clone = work / "registry";
    std::error_code ec;
    auto cleanup = [&] { fs::remove_all(work, ec); };
    auto sh = [](const std::string& cmd) { return qplat::run_shell((cmd + " >/dev/null 2>&1").c_str()); };
    const std::string q = "'" + clone.string() + "'";

    log::step("Publishing", alias + " → " + repo + log::dim("  (PR to github.com/" + regRepo + ")"));
    if (sh("gh repo clone " + regRepo + " " + q + " -- --depth 1 --branch " + branch) != 0) {
        log::err("couldn't clone github.com/" + regRepo);
        cleanup(); return 1;
    }
    const fs::path index = clone / indexPath;
    auto entries = read_kv_file(index);
    if (auto it = entries.find(alias); it != entries.end()) {
        cleanup();
        if (it->second == repo || it->second.rfind(repo + "@", 0) == 0) {
            log::ok(alias + " is already in the public registry");
            return 0;
        }
        log::err("'" + alias + "' is already taken in the public registry (→ " + it->second + ")");
        std::cerr << "    " << log::dim("pick another name: quirk register <other-name>") << "\n";
        return 1;
    }
    {
        // Insert in name order, not at the end: two registrations open at
        // once then usually touch different lines instead of always
        // conflicting on the last one.
        std::vector<std::string> lines;
        { std::ifstream in(index); for (std::string l; std::getline(in, l);) lines.push_back(l); }
        static const std::regex entryRe(R"re(^\s*([A-Za-z0-9_-]+)\s*=)re");
        size_t at = lines.size(), lastEntry = std::string::npos;
        for (size_t i = 0; i < lines.size(); i++) {
            std::smatch em;
            if (!std::regex_search(lines[i], em, entryRe)) continue;
            if (em[1].str() > alias) { at = i; break; }
            lastEntry = i;
        }
        if (at == lines.size() && lastEntry != std::string::npos) at = lastEntry + 1;
        lines.insert(lines.begin() + at, alias + " = \"" + repo + "\"");
        std::ofstream out(index);
        for (const auto& l : lines) out << l << "\n";
    }
    const std::string br = "register-" + alias;
    const std::string git = "git -C " + q;
    if (sh(git + " checkout -q -b " + br) != 0 || sh(git + " add -- " + indexPath) != 0
        || sh(git + " commit -q -m 'Register " + alias + " (" + repo + ")'") != 0) {
        log::err("couldn't commit the registry change (is git's user.name / user.email set?)");
        cleanup(); return 1;
    }
    if (dryRun) {
        std::cout << "    " << log::dim("dry run — would push branch " + br + " and open a PR with:") << "\n"
                  << std::flush;
        qplat::run_shell((git + " --no-pager diff HEAD~1 --stat --color=never; " + git
                     + " --no-pager diff HEAD~1 --color=never -U1 | grep -E '^[+ ]' | grep -v '^+++'").c_str());
        cleanup(); return 0;
    }
    // Push to the registry itself when allowed, else to your fork of it.
    std::string perm;
    {
        FILE* pp = qplat::popen_cmd(("gh api repos/" + regRepo + " --jq .permissions.push 2>/dev/null").c_str(), "r");
        char buf[16] = {0};
        if (pp) { if (fgets(buf, sizeof(buf), pp)) perm = buf; pclose(pp); }
    }
    // `register-<alias>` is this registration's own branch, so it's
    // force-pushed: re-running `quirk register` (after a conflict, or a
    // repo change) replaces the branch instead of failing on it.
    std::string head = br;
    if (perm.rfind("true", 0) == 0) {
        if (sh(git + " push -q --force origin " + br) != 0) { log::err("couldn't push to github.com/" + regRepo); cleanup(); return 1; }
    } else {
        if (sh("cd " + q + " && gh repo fork --remote --remote-name fork") != 0
            || sh(git + " push -q --force fork " + br) != 0) {
            log::err("couldn't fork github.com/" + regRepo + " and push to it");
            cleanup(); return 1;
        }
        std::string user;
        if (FILE* pp = qplat::popen_cmd("gh api user --jq .login 2>/dev/null", "r")) {
            char buf[128] = {0};
            if (fgets(buf, sizeof(buf), pp)) user = buf;
            pclose(pp);
        }
        while (!user.empty() && std::isspace((unsigned char)user.back())) user.pop_back();
        head = user + ":" + br;
    }
    // A PR already open for the branch now shows the new commit: done.
    {
        std::string open;
        if (FILE* pp = qplat::popen_cmd(("gh pr list --repo " + regRepo + " --head " + br
                              + " --state open --json url --jq '.[0].url' 2>/dev/null").c_str(), "r")) {
            char buf[512] = {0};
            if (fgets(buf, sizeof(buf), pp)) open = buf;
            pclose(pp);
        }
        while (!open.empty() && std::isspace((unsigned char)open.back())) open.pop_back();
        if (!open.empty()) {
            log::ok("updated " + open);
            std::cout << "    " << log::dim("once it's merged, anyone can run:  quirk install " + alias) << "\n";
            cleanup();
            return 0;
        }
    }
    std::string prUrl;
    {
        std::string cmd = "cd " + q + " && gh pr create --repo " + regRepo + " --base " + branch
                        + " --head " + head + " --title 'Register " + alias + "'"
                        + " --body 'Adds `" + alias + " = \"" + repo + "\"` to the registry"
                        + " (opened by `quirk register`).' 2>&1";
        if (FILE* pp = qplat::popen_cmd(cmd.c_str(), "r")) {
            char buf[512];
            while (fgets(buf, sizeof(buf), pp)) prUrl += buf;
            if (pclose(pp) != 0) { log::err("couldn't open the pull request: " + prUrl); cleanup(); return 1; }
        }
    }
    while (!prUrl.empty() && std::isspace((unsigned char)prUrl.back())) prUrl.pop_back();
    if (auto nl = prUrl.rfind('\n'); nl != std::string::npos) prUrl = prUrl.substr(nl + 1);
    log::ok("opened " + prUrl);
    std::cout << "    " << log::dim("once it's merged, anyone can run:  quirk install " + alias) << "\n";
    cleanup();
    return 0;
}

// `quirk pkg register [<alias>]` — register THIS project under a name,
// reading the manifest's `name` and `repository` fields. Lets a package
// author do one command from inside their repo and have it findable by
// short name everywhere else.
static int cmd_register(const std::vector<std::string>& args) {
    Manifest m;
    if (!read_manifest("quirk.toml", m) || m.name.empty()) {
        std::cerr << "register: no ./quirk.toml here (or missing `name =`)\n";
        std::cerr << "  Run `quirk init` first.\n";
        return 1;
    }

    // `--skip-checks`: for power users / CI that already validated.
    // `--local`: only this machine's alias, no PR. `--dry-run`: show the
    // registry change without pushing or opening the PR.
    bool skipChecks = false, localOnly = false, dryRun = false;
    std::vector<std::string> aliasArgs;
    for (auto& a : args) {
        if (a == "--skip-checks") skipChecks = true;
        else if (a == "--local")  localOnly = true;
        else if (a == "--dry-run") dryRun = true;
        else aliasArgs.push_back(a);
    }

    if (!skipChecks) {
        std::cout << "Validating " << m.name << " " << m.version << "\n\n";
        auto findings = validate_package(m);
        int errs = print_findings(findings);
        if (errs > 0) {
            std::cerr << "\nRegister aborted: fix the error(s) above first.\n";
            std::cerr << "(Override with --skip-checks if you really know what you're doing.)\n";
            return 1;
        }
        std::cout << "\n";
    }

    if (m.repository.empty()) {
        std::cerr << "register: ./quirk.toml has no `repository = ...` field\n";
        std::cerr << "  Add e.g.   repository = \"github.com/<you>/" << m.name << "\"   to your manifest first.\n";
        return 1;
    }

    // Normalize repo: strip leading https:// and trailing .git for the alias
    // value — `install_one`'s git path accepts both forms anyway.
    std::string repo = m.repository;
    auto colon = repo.find("://");
    if (colon != std::string::npos) repo = repo.substr(colon + 3);
    if (repo.size() > 4 && repo.substr(repo.size() - 4) == ".git")
        repo = repo.substr(0, repo.size() - 4);

    std::string alias = aliasArgs.empty() ? m.name : aliasArgs[0];
    // Both end up in shell commands and the registry index: keep them plain.
    static const std::regex aliasRe("^[a-z0-9][a-z0-9_-]*$");
    static const std::regex repoRe("^github\\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$");
    if (!std::regex_match(alias, aliasRe)) {
        log::err("register: '" + alias + "' isn't a valid name (lowercase letters, digits, - and _)");
        return 1;
    }
    if (!localOnly && !std::regex_match(repo, repoRe)) {
        log::err("register: the public registry needs a GitHub repository (github.com/<owner>/<repo>), got " + repo);
        std::cerr << "    " << log::dim("`quirk register --local` saves the alias for this machine only") << "\n";
        return 1;
    }
    auto aliases = read_kv_file(aliases_path());
    auto existing = aliases.find(alias);
    if (existing != aliases.end() && existing->second != repo) {
        std::cerr << "register: '" << alias << "' is already registered to "
                  << existing->second << "\n";
        std::cerr << "  Override:  quirk pkg registry add " << alias << " " << repo << "\n";
        return 1;
    }
    aliases[alias] = repo;
    write_kv_file(aliases_path(), aliases,
                  "Quirk package aliases. `name = \"github.com/owner/repo\"`");
    log::ok("saved " + alias + " → " + repo + log::dim("  (this machine: ~/.quirk/aliases.toml)"));
    if (localOnly) return 0;
    return publish_to_registry(alias, repo, dryRun);
}

// ----------------------- Advisories (security audit) ------------------
// Registry hosts a flat `advisories.toml` of known-bad versions. Local cache
// at ~/.quirk/advisories-cache.toml with a 24h TTL. `quirk pkg audit` reads
// quirk.lock and reports any matches.

struct Advisory {
    std::string id;            // QSA-####
    std::string package;       // affected package name
    std::string versions;      // semver range (e.g. "<0.2.0,>=0.1.0")
    std::string severity;      // "low" | "moderate" | "high" | "critical"
    std::string title;
    std::string description;
    std::string fix;
    std::string url;
};

static fs::path advisories_cache_path() {
    fs::path q = quirk_home_dir();
    return q.empty() ? fs::path{} : q / "advisories-cache.toml";
}

// Derive an advisory-index URL from the registry URL. Convention: same repo,
// `advisories.toml` instead of `index.toml`.
static std::string resolve_advisories_url() {
    std::string idx = resolve_registry_url();
    auto pos = idx.rfind("index.toml");
    if (pos != std::string::npos) return idx.substr(0, pos) + "advisories.toml";
    return idx + "/advisories.toml";
}

static std::vector<Advisory> read_advisories(const fs::path& path) {
    std::vector<Advisory> out;
    std::ifstream in(path);
    if (!in) return out;
    Advisory cur;
    bool inAdv = false;
    auto flush = [&]() {
        if (inAdv && !cur.package.empty()) out.push_back(cur);
        cur = Advisory{};
        inAdv = false;
    };
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        if (t == "[[advisory]]") { flush(); inAdv = true; continue; }
        if (!inAdv) continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(t.substr(0, eq));
        std::string v = unquote(trim(t.substr(eq + 1)));
        if      (k == "id")          cur.id          = v;
        else if (k == "package")     cur.package     = v;
        else if (k == "versions")    cur.versions    = v;
        else if (k == "severity")    cur.severity    = v;
        else if (k == "title")       cur.title       = v;
        else if (k == "description") cur.description = v;
        else if (k == "fix")         cur.fix         = v;
        else if (k == "url")         cur.url         = v;
    }
    flush();
    return out;
}

// Pull the latest advisory list. Uses the local cache if fresh (24h).
static int fetch_advisories(bool forceRefresh, bool quiet = false) {
    fs::path cache = advisories_cache_path();
    if (cache.empty()) return 1;
    if (!forceRefresh && fs::exists(cache)) {
        struct stat st;
        if (::stat(cache.string().c_str(), &st) == 0
            && ::time(nullptr) - st.st_mtime < 24 * 60 * 60) {
            return 0;  // cache is fresh
        }
    }
    std::string url = resolve_advisories_url();
    fs::path tmp = cache.string() + ".tmp";
    net::Result r = net::download(url, tmp, quiet ? "" : "advisories" + log::dim("  " + url));
    if (!r.ok) {
        if (!quiet) log::warn("couldn't fetch advisories: " + net::describe(r)
                              + " — continuing with the cached list (may be stale)");
        return 0;   // soft-fail: keep old cache
    }
    std::error_code ec;
    fs::rename(tmp, cache, ec);
    return 0;
}

// Severity → numeric for sorting / exit codes.
static int severity_rank(const std::string& s) {
    if (s == "critical") return 4;
    if (s == "high")     return 3;
    if (s == "moderate") return 2;
    if (s == "low")      return 1;
    return 0;
}

// `quirk pkg audit` — check installed deps against the advisory list.
static int cmd_audit(const std::vector<std::string>& args) {
    bool refresh = false;
    std::string minSeverity;     // empty = report all
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--refresh") refresh = true;
        else if (args[i] == "--severity") {
            if (i + 1 >= args.size()) {
                std::cerr << "audit: --severity requires a level (low|moderate|high|critical)\n";
                return 1;
            }
            minSeverity = args[++i];
        }
    }

    fetch_advisories(refresh);
    auto advisories = read_advisories(advisories_cache_path());
    if (advisories.empty()) {
        std::cout << "audit: no advisories available "
                  << "(empty cache or registry has no advisories.toml)\n";
        return 0;
    }

    // Build a name → version map of what's installed in this project.
    // Prefer quirk.lock (more precise); fall back to scanning packages/.
    std::map<std::string, std::string> installed;
    auto lock = read_lockfile("quirk.lock");
    if (!lock.empty()) {
        for (auto& [name, e] : lock) installed[name] = e.version;
    } else {
        fs::path pkgRoot = package_install_dir();
        if (fs::is_directory(pkgRoot)) {
            for (auto& entry : fs::directory_iterator(pkgRoot)) {
                std::string fn = entry.path().filename().string();
                if (fn.empty() || fn[0] == '.') continue;
                if (fn.size() > 10 && fn.substr(fn.size() - 10) == ".dist-info") continue;
                Manifest m;
                if (read_manifest((entry.path() / "quirk.toml").string(), m) && !m.version.empty())
                    installed[fn] = m.version;
            }
        }
    }

    if (installed.empty()) {
        std::cout << "audit: no installed packages to check.\n";
        return 0;
    }

    // Match.
    std::vector<Advisory> hits;
    int minRank = minSeverity.empty() ? 0 : severity_rank(minSeverity);
    for (auto& adv : advisories) {
        auto it = installed.find(adv.package);
        if (it == installed.end()) continue;
        if (!version_satisfies(it->second, adv.versions)) continue;
        if (severity_rank(adv.severity) < minRank) continue;
        hits.push_back(adv);
    }

    std::cout << "Audited " << installed.size() << " package(s) against "
              << advisories.size() << " advisor" << (advisories.size() == 1 ? "y" : "ies") << ".\n";
    if (hits.empty()) {
        std::cout << "\nNo known issues.\n";
        return 0;
    }

    // Sort hits by severity desc, then by name.
    std::sort(hits.begin(), hits.end(), [](const Advisory& a, const Advisory& b) {
        int ra = severity_rank(a.severity), rb = severity_rank(b.severity);
        if (ra != rb) return ra > rb;
        return a.package < b.package;
    });

    std::cout << "\n" << hits.size() << " issue(s) found:\n\n";
    for (auto& a : hits) {
        const char* glyph = severity_rank(a.severity) >= 3 ? "✗" : "⚠";
        std::cout << "  " << glyph << " [" << (a.severity.empty() ? "?" : a.severity)
                  << "] " << a.package << " " << installed[a.package]
                  << "  (" << a.id << ")\n";
        if (!a.title.empty())    std::cout << "      " << a.title << "\n";
        if (!a.versions.empty()) std::cout << "      vulnerable: " << a.versions << "\n";
        if (!a.fix.empty())      std::cout << "      fix:        " << a.fix << "\n";
        if (!a.url.empty())      std::cout << "      ref:        " << a.url << "\n";
        std::cout << "\n";
    }
    return 1;
}

// `quirk pkg registry <subcommand>` — manage name → URL mappings so users
// can `quirk pkg install <name>` instead of typing full git URLs.
static int cmd_registry(const std::vector<std::string>& args) {
    std::string sub = args.empty() ? "list" : args[0];
    if (sub == "-l" || sub == "--list") sub = "list";

    if (sub == "list") {
        auto aliases  = read_kv_file(aliases_path());
        auto registry = read_kv_file(registry_cache_path());
        const auto& builtin = stdlib_registry();
        if (aliases.empty() && registry.empty() && builtin.empty()) {
            std::cout << "No registered names.\n"
                      << "  add one:    quirk pkg registry add <name> <url>\n"
                      << "  fetch idx:  quirk pkg registry update\n";
            return 0;
        }
        auto printRows = [](const std::string& title, const std::map<std::string, std::string>& m) {
            if (m.empty()) return;
            std::cout << title << ":\n";
            size_t pad = 0;
            for (auto& kv : m) if (kv.first.size() > pad) pad = kv.first.size();
            for (auto& kv : m) {
                std::cout << "  " << kv.first;
                for (size_t i = kv.first.size(); i < pad + 2; i++) std::cout << ' ';
                std::cout << kv.second << "\n";
            }
        };
        printRows("Local aliases (~/.quirk/aliases.toml)", aliases);
        if (!aliases.empty() && (!registry.empty() || !builtin.empty())) std::cout << "\n";
        printRows("Registry (~/.quirk/registry-cache.toml)", registry);
        if (!registry.empty() && !builtin.empty()) std::cout << "\n";
        printRows("Built-in stdlib repos (compiler-shipped)", builtin);
        return 0;
    }

    if (sub == "search") {
        if (args.size() < 2) {
            std::cerr << "registry search: need a query string\n";
            return 1;
        }
        const std::string& q = args[1];
        auto check = [&](const std::map<std::string, std::string>& m) {
            for (auto& kv : m) {
                if (kv.first.find(q)  != std::string::npos
                 || kv.second.find(q) != std::string::npos) {
                    std::cout << "  " << kv.first << "  " << kv.second << "\n";
                }
            }
        };
        check(read_kv_file(aliases_path()));
        check(read_kv_file(registry_cache_path()));
        return 0;
    }

    if (sub == "add") {
        if (args.size() < 3) {
            std::cerr << "registry add: usage `quirk pkg registry add <name> <url>`\n";
            return 1;
        }
        auto aliases = read_kv_file(aliases_path());
        aliases[args[1]] = args[2];
        write_kv_file(aliases_path(), aliases,
                      "Quirk package aliases. `name = \"github.com/owner/repo\"`");
        std::cout << "Added: " << args[1] << " → " << args[2] << "\n";
        return 0;
    }

    if (sub == "remove") {
        if (args.size() < 2) {
            std::cerr << "registry remove: need a name\n";
            return 1;
        }
        auto aliases = read_kv_file(aliases_path());
        auto it = aliases.find(args[1]);
        if (it == aliases.end()) {
            std::cerr << "registry remove: '" << args[1] << "' not found in local aliases\n";
            return 1;
        }
        aliases.erase(it);
        write_kv_file(aliases_path(), aliases,
                      "Quirk package aliases. `name = \"github.com/owner/repo\"`");
        std::cout << "Removed: " << args[1] << "\n";
        return 0;
    }

    if (sub == "update") {
        std::string url = resolve_registry_url();
        fs::path tmp = registry_cache_path().string() + ".tmp";
        net::Result r = net::download(url, tmp, "registry index" + log::dim("  " + url));
        if (!r.ok) {
            log::err("registry update: " + net::describe(r));
            std::cerr << "    " << log::dim("local aliases (`registry add`) still work") << "\n";
            return 1;
        }
        std::error_code ec;
        fs::rename(tmp, registry_cache_path(), ec);
        auto kv = read_kv_file(registry_cache_path());
        log::ok("registry cached (" + std::to_string(kv.size()) + " packages)");
        return 0;
    }

    if (sub == "url") {
        // Print or set the configured registry URL. Accepts short forms
        // like `github.com/owner/repo` or just `owner/repo`; we store the
        // user's input verbatim and expand at fetch time so the config file
        // stays readable.
        if (args.size() == 1) {
            auto cfg = read_kv_file(config_path());
            auto it = cfg.find("registry");
            std::string raw = (it != cfg.end()) ? it->second : std::string(DEFAULT_REGISTRY_URL);
            std::string full = expand_registry_url(raw);
            std::cout << raw << "\n";
            if (full != raw) std::cout << "  → " << full << "\n";
            return 0;
        }
        auto cfg = read_kv_file(config_path());
        cfg["registry"] = args[1];
        write_kv_file(config_path(), cfg, "Quirk config");
        std::string full = expand_registry_url(args[1]);
        std::cout << "Registry: " << args[1];
        if (full != args[1]) std::cout << "\n      → " << full;
        std::cout << "\n";
        return 0;
    }

    std::cerr << "registry: unknown subcommand '" << sub << "'\n";
    std::cerr << "  usage: quirk pkg registry list\n";
    std::cerr << "         quirk pkg registry search <query>\n";
    std::cerr << "         quirk pkg registry add <name> <url>\n";
    std::cerr << "         quirk pkg registry remove <name>\n";
    std::cerr << "         quirk pkg registry update\n";
    std::cerr << "         quirk pkg registry url [<url>]\n";
    return 1;
}

// `quirk cache <subcommand>` — manage the cross-project version cache.
static int cmd_cache(const std::vector<std::string>& args) {
    fs::path cdir = cache_dir();
    std::string sub = args.empty() ? "list" : args[0];
    if (sub == "-l" || sub == "--list") sub = "list";

    if (sub == "list") {
        // `quirk cache list [pkg]` — show cached versions overall or filter to one pkg
        std::string filter = args.size() > 1 ? args[1] : "";
        if (!fs::is_directory(cdir)) {
            std::cout << "Cache empty.\n";
            return 0;
        }
        std::map<std::string, std::vector<std::string>> byPkg;
        for (auto& e : fs::directory_iterator(cdir)) {
            std::string fn = e.path().filename().string();
            auto dash = fn.find_last_of('-');
            if (dash == std::string::npos) continue;
            std::string n = fn.substr(0, dash);
            std::string v = fn.substr(dash + 1);
            if (!filter.empty() && n != filter) continue;
            byPkg[n].push_back(v);
        }
        if (byPkg.empty()) {
            std::cout << (filter.empty() ? "No cached packages." : ("No cached versions for '" + filter + "'.")) << "\n";
            // If the cache dir has bitcode/AOT content but no package
            // tarballs, nudge the user toward `info` — the old "Cache
            // empty." message was misleading when hundreds of MB of
            // bitcode entries were sitting right there.
            if (filter.empty()) {
                bool hasCompileCache = false;
                std::error_code ec;
                for (auto& e : fs::directory_iterator(cdir, ec)) {
                    if ((e.is_regular_file() && e.path().extension() == ".bc") ||
                        (e.is_directory() && e.path().filename() == "build")) {
                        hasCompileCache = true; break;
                    }
                }
                if (hasCompileCache) {
                    std::cout << "  (bitcode / AOT entries present — see `quirk cache info`)\n";
                }
            }
            return 0;
        }
        for (auto& kv : byPkg) {
            std::sort(kv.second.begin(), kv.second.end(), [](const std::string& a, const std::string& b){
                return compare_versions(a, b) < 0;
            });
            std::cout << kv.first << ":";
            for (auto& v : kv.second) std::cout << " " << v;
            std::cout << "\n";
        }
        return 0;
    }
    if (sub == "clean") {
        // `quirk cache clean [pkg[@ver] | compile]` — wipe cache
        // (filtered). Special filter `compile` targets the bitcode +
        // AOT-build caches only, leaving downloaded package tarballs
        // alone — useful when you suspect stale IR without wanting to
        // re-download every stdlib package. Bare `quirk cache clean`
        // wipes everything (bitcode + build/ + tarballs).
        if (!fs::is_directory(cdir)) { std::cout << "Cache empty.\n"; return 0; }
        if (args.size() < 2) {
            // Wipe everything
            for (auto& e : fs::directory_iterator(cdir)) fs::remove_all(e.path());
            std::cout << "Cache cleared.\n";
            return 0;
        }
        if (args[1] == "compile") {
            int bcRemoved = 0;
            for (auto& e : fs::directory_iterator(cdir)) {
                if (e.is_regular_file() && e.path().extension() == ".bc") {
                    fs::remove(e.path()); bcRemoved++;
                }
            }
            std::error_code ec;
            bool buildWiped = false;
            fs::path buildDir = cdir / "build";
            if (fs::is_directory(buildDir, ec)) {
                fs::remove_all(buildDir, ec);
                buildWiped = !ec;
            }
            std::cout << "Removed " << bcRemoved << " bitcode entries"
                      << (buildWiped ? " + AOT build tree" : "")
                      << ". Package tarballs left alone.\n";
            return 0;
        }
        std::string target = args[1];
        std::string n = target, v;
        auto at = target.find('@');
        if (at != std::string::npos) { n = target.substr(0, at); v = target.substr(at + 1); }
        int removed = 0;
        for (auto& e : fs::directory_iterator(cdir)) {
            std::string fn = e.path().filename().string();
            auto dash = fn.find_last_of('-');
            if (dash == std::string::npos) continue;
            std::string en = fn.substr(0, dash);
            std::string ev = fn.substr(dash + 1);
            if (en != n) continue;
            if (!v.empty() && ev != v) continue;
            fs::remove_all(e.path());
            removed++;
        }
        std::cout << "Removed " << removed << " cache entries.\n";
        return 0;
    }
    if (sub == "info") {
        // `quirk cache info` — statistics for both caches. Useful for
        // debugging staleness ("did my last edit invalidate the
        // cache?") and disk usage.
        if (!fs::is_directory(cdir)) { std::cout << "Cache empty (dir does not exist).\n"; return 0; }
        int bitcodeEntries = 0;
        uintmax_t bitcodeBytes = 0;
        int packageEntries = 0;
        uintmax_t packageBytes = 0;
        int aotEntries = 0;
        uintmax_t aotBytes = 0;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(cdir, ec)) {
            if (e.is_regular_file() && e.path().extension() == ".bc") {
                bitcodeEntries++;
                bitcodeBytes += fs::file_size(e.path(), ec);
            } else if (e.is_directory() && e.path().filename() == "build") {
                for (auto& b : fs::recursive_directory_iterator(e.path(), ec)) {
                    if (b.is_regular_file()) {
                        aotEntries++;
                        aotBytes += fs::file_size(b.path(), ec);
                    }
                }
            } else if (e.is_directory()) {
                // pkg-version tarball dirs
                packageEntries++;
                for (auto& p : fs::recursive_directory_iterator(e.path(), ec)) {
                    if (p.is_regular_file()) packageBytes += fs::file_size(p.path(), ec);
                }
            }
        }
        auto mb = [](uintmax_t b) {
            double m = double(b) / (1024.0 * 1024.0);
            char buf[32]; snprintf(buf, sizeof(buf), "%.2f MB", m);
            return std::string(buf);
        };
        std::cout << "Cache directory: " << cdir.string() << "\n";
        std::cout << "  bitcode:  " << bitcodeEntries << " entries, " << mb(bitcodeBytes) << "\n";
        std::cout << "  aot:      " << aotEntries    << " entries, " << mb(aotBytes)    << "\n";
        std::cout << "  packages: " << packageEntries << " entries, " << mb(packageBytes) << "\n";
        // Mirrors cacheBudgetBytes() in Compiler.cpp (bitcode + aot only).
        const char* maxEnv = std::getenv("QUIRK_CACHE_MAX_MB");
        std::cout << "  budget:   " << (maxEnv && *maxEnv ? maxEnv : "512")
                  << " MB for bitcode + aot (LRU eviction; set QUIRK_CACHE_MAX_MB)\n";
        std::cout << "\n"
                  << "  To wipe compile cache only:  quirk cache clean compile\n"
                  << "  To wipe everything:          quirk cache clean\n";
        return 0;
    }
    if (sub == "dir") {
        std::cout << cdir.string() << "\n";
        return 0;
    }
    std::cerr << "cache: unknown subcommand '" << sub << "'\n";
    std::cerr << "  usage: quirk cache list [<pkg>]\n";
    std::cerr << "         quirk cache info\n";
    std::cerr << "         quirk cache clean [<pkg>[@<ver>] | compile]\n";
    std::cerr << "         quirk cache dir\n";
    return 1;
}

static int cmd_version() {
    std::cout << "quirk " << QUIRK_VERSION << "\n";
    return 0;
}

// `quirk watch <file> [args...]` — the same as `quirk run --watch <file>`
// (Watch.hpp): run it, and again on every change to the project's files;
// a server is stopped and started again. (It used to need inotifywait /
// fswatch, watched only the file's folder, and waited for each run to end
// — a server never did, so it was never run again.)
static int cmd_watch(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::cout << "quirk watch <file.qk> [args...]\n"
                     "    The same as `quirk run --watch <file.qk>`: run it, and again each\n"
                     "    time a project file changes (.qk .html .css .js .toml). Checked\n"
                     "    first — if it doesn't compile, the running version keeps running.\n";
        return args.empty() ? 1 : 0;
    }
    if (!fs::exists(args[0])) {
        std::cerr << "watch: file not found: " << args[0] << "\n";
        return 1;
    }
    std::string bin = self_binary();
    std::vector<std::string> argv{bin};
    for (auto& a : args) argv.push_back(a);
    return qwatch::run(bin, argv, args[0]);
}

// `quirk check <file>` — lex + parse + Sema only, skip Codegen and
// execution. Fast type-check pass for editor-loop / CI-lint use;
// same diagnostics as a full compile, but no LLVM IR generation and
// no run. Under the hood this just re-execs the compiler with the
// existing `--check` flag.
//
// Named `cmd_typecheck` to avoid collision with the existing
// `cmd_check` (which is `quirk pkg check` — quirk.toml manifest
// validation). Dispatcher (below) routes `quirk check` to this OR
// to `cmd_check` based on the first argument: if it looks like a
// `.quirk` file, we're in source-check mode.
static int cmd_typecheck(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::cout << "quirk check <file.qk>\n"
                     "    Lex + parse + Sema only. No codegen, no run.\n"
                     "    Same diagnostics as a full compile; ~5x faster.\n";
        return args.empty() ? 1 : 0;
    }
    std::string bin = self_binary();
    std::vector<std::string> argv = { bin, "--check" };
    for (auto& a : args) argv.push_back(a);
    std::vector<char*> cargv;
    for (auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
    cargv.push_back(nullptr);
    execvp(bin.c_str(), cargv.data());
    // If exec fails, fall through with an error — user asked for
    // `quirk check`, we can't run it.
    std::cerr << "check: exec failed: " << bin << "\n";
    return 1;
}

// `quirk explain <code>` — show the docs page for a diagnostic code.
// Codes are the `Q0042` prefix on error messages (v5.3.7+). Accepts:
//     Q0100      — full form
//     q0100      — case-insensitive
//     100        — bare number
static int cmd_explain(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::cout << "quirk explain <code>\n"
                     "    Print the docs page for a diagnostic error code.\n"
                     "    Codes appear in error output as `[Q0042 ERROR]`.\n"
                     "\n"
                     "Examples:\n"
                     "    quirk explain Q0100\n"
                     "    quirk explain 100\n"
                     "\n"
                     "List every known code with `quirk explain list`.\n";
        return args.empty() ? 1 : 0;
    }
    if (args[0] == "list") {
        std::cout << "Known error codes:\n";
        for (const auto& d : quirk::errorDocs()) {
            std::cout << "  " << quirk::formatCode(d.code) << "  " << d.title << "\n";
        }
        std::cout << "\nUse `quirk explain <code>` for the full docs page.\n";
        return 0;
    }
    // Parse Q0042 / q0042 / 42 → int
    std::string raw = args[0];
    int code = 0;
    if (raw.size() >= 2 && (raw[0] == 'Q' || raw[0] == 'q')) raw = raw.substr(1);
    try { code = std::stoi(raw); }
    catch (...) { std::cerr << "explain: not a valid code: " << args[0] << "\n"; return 1; }

    const quirk::ErrorDoc* doc = quirk::lookupErrorDoc(code);
    if (!doc) {
        std::cerr << "explain: no docs page for " << quirk::formatCode(code) << "\n";
        std::cerr << "  (`quirk explain list` shows all known codes)\n";
        return 1;
    }
    std::cout << "\033[1;36m" << quirk::formatCode(doc->code) << "\033[0m  \033[1m"
              << doc->title << "\033[0m\n\n";
    std::cout << doc->summary << "\n\n";
    std::cout << "\033[1;33mFix:\033[0m " << doc->hint << "\n\n";
    std::cout << "\033[1;33mExample:\033[0m\n";
    // Indent the example block by 4 spaces.
    std::string ex = doc->example;
    std::istringstream is(ex);
    std::string ln;
    while (std::getline(is, ln)) std::cout << "    " << ln << "\n";
    return 0;
}

// `quirk eval "<code>"` — wrap the code in `define main() { ... }` and run it.
// We write a temp file and re-exec ourselves so the normal compile path runs.
static int cmd_eval(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "eval: need a code string\n";
        std::cerr << "  e.g. quirk eval 'print(\"hi\")'\n";
        return 1;
    }
    std::string code;
    for (size_t i = 0; i < args.size(); i++) {
        if (i) code += " ";
        code += args[i];
    }
    fs::path tmp = fs::temp_directory_path()
        / ("quirk_eval_" + std::to_string(getpid()) + ".quirk");
    {
        // Imports go above main(): a `use` inside a function body doesn't
        // import anything (`quirk eval 'use process ...'` then resolved
        // `process.run` to sys.run).
        std::istringstream lines(code);
        std::string line, imports, body;
        bool inBody = false;
        while (std::getline(lines, line)) {
            std::string t = line.substr(std::min(line.find_first_not_of(" \t"), line.size()));
            bool isImport = !inBody && (t.rfind("use ", 0) == 0 || t.rfind("from ", 0) == 0);
            if (isImport) imports += t + "\n";
            else { if (!t.empty()) inBody = true; body += "    " + line + "\n"; }
        }
        std::ofstream out(tmp);
        out << imports << "define main() -> void {\n" << body << "}\n";
    }
    std::string cmd = "\"" + self_binary() + "\" \"" + tmp.string() + "\"";
    int rc = qplat::run_shell(cmd.c_str());
    std::error_code ec;
    fs::remove(tmp, ec);
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
}

// Find the entry .quirk file of a named module by mirroring the compiler's
// resolveImportPath: search install dirs + stdlib + project-local for the
// usual layouts (X.quirk, X/index.quirk, X/src/index.quirk, X/current/src/index.quirk).
static fs::path locate_module_file(const std::string& name) {
    std::vector<fs::path> roots;
    roots.push_back(fs::current_path() / "packages");
    if (const char* h = std::getenv("QUIRK_HOME")) {
        fs::path home(h);
        roots.push_back(home / "lib" / "quirk" / "packages");
        roots.push_back(home / "lib" / "quirk" / "stdlib");
        roots.push_back(home / "lib" / "quirk");
        roots.push_back(home / "libs");
    }
    if (const char* hm = qplat::home_env())
        roots.push_back(fs::path(hm) / ".quirk" / "packages");
    fs::path stdlib = find_system_stdlib();
    if (!stdlib.empty()) roots.push_back(stdlib);

    for (const auto& root : roots) {
        for (const fs::path& stem : {
                root / name,
                root / name / "index",
                root / name / "src" / "index",
                root / name / "src" / name,
                root / name / "current" / "src" / "index",
                root / name / "current" / "src" / name,
             }) {
            for (const auto& c : quirk_src::variants(stem.string()))
                if (fs::exists(c)) return c;
        }
    }
    return {};
}

// `quirk script <name>` — run a named script from `./quirk.toml [scripts]`.
// Each script is a shell command; we hand it to the shell verbatim so users
// can chain commands. Extra args appended after the command.
static int cmd_script(const std::vector<std::string>& args) {
    if (args.empty()) {
        // List available scripts when called with no args.
        Manifest pm;
        if (!read_manifest("quirk.toml", pm) || pm.scripts.empty()) {
            std::cerr << "script: no scripts defined in ./quirk.toml\n";
            std::cerr << "  add a [scripts] block: e.g.   test = \"quirk run tests/all.quirk\"\n";
            return 1;
        }
        std::cout << "Scripts in ./quirk.toml:\n";
        size_t pad = 0;
        for (auto& s : pm.scripts) if (s.first.size() > pad) pad = s.first.size();
        for (auto& s : pm.scripts) {
            std::cout << "  " << s.first;
            for (size_t i = s.first.size(); i < pad + 2; i++) std::cout << ' ';
            std::cout << s.second << "\n";
        }
        return 0;
    }
    Manifest pm;
    if (!read_manifest("quirk.toml", pm)) {
        std::cerr << "script: no quirk.toml here\n";
        return 1;
    }
    const std::string& name = args[0];
    for (auto& s : pm.scripts) {
        if (s.first != name) continue;
        std::string cmd = s.second;
        for (size_t i = 1; i < args.size(); i++) cmd += " \"" + args[i] + "\"";
        int rc = qplat::run_shell(cmd.c_str());
        return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
    }
    std::cerr << "script: '" << name << "' not found in ./quirk.toml [scripts]\n";
    if (!pm.scripts.empty()) {
        std::cerr << "  available:";
        for (auto& s : pm.scripts) std::cerr << " " << s.first;
        std::cerr << "\n";
    }
    return 1;
}

// `quirk module <name> [args...]` — locate the module's entry file and run
// it. The module is expected to define `main()`; if it doesn't, the compiler
// errors out cleanly.
// `quirk resolve <name>` — print the absolute path of the source file
// that `use <name>` would load, or exit non-zero if it doesn't resolve.
// Used by the LSP for cross-file go-to-definition; also handy from the
// shell to confirm where a given import lands when debugging the
// resolver chain. Doesn't try to mirror Compiler.cpp's full
// `resolveImportPath` (which also handles relative `.foo` imports);
// `locate_module_file` is the right shape for absolute names.
static int cmd_resolve(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        std::cout <<
            "quirk resolve <name>\n"
            "    Print the absolute path of the source file that\n"
            "    `use <name>` would load. Exits 0 + prints the path on a\n"
            "    hit, exits 1 + prints to stderr on a miss.\n";
        return args.empty() ? 1 : 0;
    }
    const std::string& name = args[0];
    fs::path p = locate_module_file(name);
    // `locate_module_file` treats the input as a single directory name;
    // dotted module names like `typing.primitives.int` need the dots
    // turned into path separators so the file structure under `packages/
    // typing/primitives/int.quirk` is reachable. Try the dotted form
    // first (so a literal `foo.bar` directory wins on disk if it
    // exists), then the path form.
    if (p.empty() && name.find('.') != std::string::npos) {
        std::string asPath = name;
        std::replace(asPath.begin(), asPath.end(), '.', '/');
        p = locate_module_file(asPath);
    }
    if (p.empty()) {
        std::cerr << "resolve: '" << name << "' not found in any search path\n";
        std::cerr << "  (run `quirk env` to see the search paths)\n";
        return 1;
    }
    std::cout << fs::absolute(p).string() << "\n";
    return 0;
}

static int cmd_module(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "module: need a module name\n";
        std::cerr << "  e.g. quirk module test\n";
        return 1;
    }
    const std::string& name = args[0];
    fs::path file = locate_module_file(name);
    if (file.empty()) {
        std::cerr << "module: '" << name << "' not found in any search path\n";
        std::cerr << "  (run `quirk env` to see search paths)\n";
        return 1;
    }
    std::string cmd = "\"" + self_binary() + "\" \"" + file.string() + "\"";
    for (size_t i = 1; i < args.size(); i++) cmd += " \"" + args[i] + "\"";
    int rc = qplat::run_shell(cmd.c_str());
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
}

// `quirk deps` — print installed packages in `name = "version"` form.
// Output is suitable for redirecting into a `quirk.toml` [deps] block.
static int cmd_deps() {
    fs::path pkgDir = package_install_dir();
    if (!fs::is_directory(pkgDir)) {
        std::cout << "# (no packages installed)\n";
        return 0;
    }
    bool any = false;
    for (auto& entry : fs::directory_iterator(pkgDir)) {
        std::string fn = entry.path().filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        if (fn.size() > 10 && fn.substr(fn.size() - 10) == ".dist-info") continue;
        if (!fs::is_directory(entry.path()) && !fs::is_symlink(entry.path())) continue;
        std::string ver = read_current_version(pkgDir, fn);
        if (ver.empty()) {
            Manifest m;
            if (read_manifest((entry.path() / "quirk.toml").string(), m))
                ver = m.version.empty() ? "0.0.0" : m.version;
            else
                ver = "0.0.0";
        }
        std::cout << fn << " = \"" << ver << "\"\n";
        any = true;
    }
    if (!any) std::cout << "# (no packages installed)\n";
    return 0;
}

// `quirk env` — print the resolution context for debugging.
static int cmd_env() {
    const char* envHome = std::getenv("QUIRK_HOME");
    bool isVenv = envHome && fs::exists(fs::path(envHome) / "bin" / "activate");
    auto kv = [](const std::string& k, const std::string& v) {
        std::cout << log::dim(k + std::string(16 - k.size(), ' ')) << v << "\n";
    };
    kv("quirk:",      self_binary());
    kv("version:",    QUIRK_VERSION);
    kv("QUIRK_HOME:", envHome ? envHome : log::dim("(unset)"));
    kv("in venv:",    isVenv ? (std::string(log::GREEN()) + "yes" + log::RESET())
                              : (std::string(log::dim("no"))));

    // If activated, surface the venv's metadata inline — saves a separate
    // `quirk venv info` call for the common case.
    if (isVenv) {
        auto cfg = read_venv_cfg(envHome);
        if (cfg.count("created"))  kv("  created:",  cfg["created"]);
        if (cfg.count("version"))  kv("  built by:", cfg["version"]);
        bool versionMismatch = cfg.count("version") && cfg["version"] != QUIRK_VERSION;
        if (versionMismatch) {
            std::cout << "    " << log::YELLOW() << "⚠ this venv was created by compiler "
                      << cfg["version"] << ", but you're running " << QUIRK_VERSION << log::RESET() << "\n"
                      << "    " << log::dim("→ run `quirk venv repair` to refresh it") << "\n";
        }
    }

    fs::path proj = find_project_root(fs::current_path());
    kv("project root:", proj.empty() ? log::dim("(none)") : proj.string());
    kv("install dir:",  package_install_dir().string());
    fs::path stdlib = find_system_stdlib();
    kv("stdlib:",       stdlib.empty() ? log::dim("(not found)") : stdlib.string());
    kv("stdlib v:",     std::string(QUIRK_VERSION)
                      + log::dim("  (bundled with compiler — `quirk stdlib` to inspect)"));
    kv("user-global:",  qplat::home_env()
        ? std::string(qplat::home_env()) + "/.quirk/packages"
        : log::dim("(no $HOME)"));
    return 0;
}

// `quirk stdlib` introspection. Stdlib version is coupled to the compiler
// today (one number for both), but we expose it through a dedicated verb so
// users can ask "what stdlib am I using and where is it" without grepping
// `quirk env`. Future-proofs the surface if we ever split the two.
//
// Subcommands:
//   quirk stdlib                  → list (default)
//   quirk stdlib version          → print version
//   quirk stdlib path             → print root path
//   quirk stdlib list             → list modules
//   quirk stdlib show <mod>       → list files inside a module
static int cmd_stdlib(const std::vector<std::string>& args) {
    fs::path stdlib = find_system_stdlib();

    std::string sub = args.empty() ? "list" : args[0];
    if (sub == "-l" || sub == "--list") sub = "list";

    if (sub == "version") {
        std::cout << QUIRK_VERSION << "\n";
        return 0;
    }
    if (sub == "path") {
        if (stdlib.empty()) { log::err("stdlib not found on this system"); return 1; }
        std::cout << stdlib.string() << "\n";
        return 0;
    }
    if (sub == "list") {
        if (stdlib.empty()) { log::err("stdlib not found on this system"); return 1; }
        std::vector<std::string> mods;
        for (auto& e : fs::directory_iterator(stdlib)) {
            if (!e.is_directory()) continue;
            std::string n = e.path().filename().string();
            if (n.empty() || n[0] == '.' || n == "packages") continue;
            mods.push_back(n);
        }
        std::sort(mods.begin(), mods.end());
        std::cout << log::bold(std::to_string(mods.size()) + " stdlib module(s)")
                  << log::dim(" — " + stdlib.string() + "  (bundled with quirk " + QUIRK_VERSION + ")") << "\n";
        size_t pad = 0;
        for (auto& m : mods) if (m.size() > pad) pad = m.size();
        for (auto& m : mods) {
            // Count .quirk files for a quick "size" hint.
            int files = 0;
            for (auto& e : fs::recursive_directory_iterator(stdlib / m)) {
                if (e.is_regular_file() && quirk_src::is_source(e.path().string())) files++;
            }
            std::string ver;
            std::ifstream vin(stdlib / m / ".version");
            vin >> ver;
            if (!ver.empty() && ver[0] == 'v') ver = ver.substr(1);
            std::cout << "  " << m;
            for (size_t i = m.size(); i < pad + 2; i++) std::cout << ' ';
            std::cout << (ver.empty() ? log::dim("?") : ver);
            for (size_t i = ver.empty() ? 1 : ver.size(); i < 9; i++) std::cout << ' ';
            std::cout << log::dim(std::to_string(files) + " file" + (files == 1 ? "" : "s")) << "\n";
        }
        return 0;
    }
    if (sub == "show") {
        if (args.size() < 2) { log::err("stdlib show: need a module name"); return 1; }
        if (stdlib.empty()) { log::err("stdlib not found on this system"); return 1; }
        const std::string& mod = args[1];
        fs::path modPath = stdlib / mod;
        if (!fs::is_directory(modPath)) {
            log::err("stdlib has no module '" + mod + "'");
            std::cerr << "    " << log::dim("(`quirk stdlib list` shows what's available)") << "\n";
            return 1;
        }
        std::cout << log::bold(mod) << log::dim("  " + modPath.string()) << "\n";
        std::vector<fs::path> files;
        for (auto& e : fs::recursive_directory_iterator(modPath)) {
            if (e.is_regular_file() && quirk_src::is_source(e.path().string()))
                files.push_back(fs::relative(e.path(), modPath));
        }
        std::sort(files.begin(), files.end());
        for (auto& f : files) std::cout << "  " << f.string() << "\n";
        return 0;
    }

    std::cerr << "stdlib: unknown subcommand '" << sub << "'\n"
              << "    usage: quirk stdlib [version|path|list|show <mod>]\n";
    return 1;
}

// `quirk new <name>` — scaffold a new package: directory, quirk.toml, src/,
// tests/, .gitignore. Like `cargo new` or `npm init -y`.
// `quirk new --web <name>`: a web app (web package) — routes, a template,
// a stylesheet, a JSON API and tests through web.TestClient. "myapp" in
// each file becomes the project's name.
static const char* kWebIndex = R"QWEB(// myapp — a web app (quirk new --web). Run:  quirk run --watch src/index.qk
use web
use sys

// The app: routes, middleware, pages. Tests build it too (tests/).
define make_app() -> web.App {
    app := web.App()
    app.use(web.logger())
    app.use(web.static("public"))
    notes := ["Edit src/index.qk", "Open views/index.html", "Run quirk test"]

    // A page, from the template views/index.html.
    app.get("/", fn(req, res) {
        res.render("index.html", {"title": "myapp", "notes": notes})
    })

    // A JSON API.
    app.get("/api/notes", fn(req, res) {
        res.json(notes)
    })
    app.post("/api/notes", fn(req, res) {
        body: Map = req.json()
        if body == null or not body.has("text") { throw web.HttpError(400, "send {\"text\": ...}") }
        notes.append(body["text"])
        res.status(201).json({"count": notes.length()})
    })
    app.get("/api/notes/:id", fn(req, res) {
        i := Int(req.params["id"])
        if i < 0 or i >= notes.length() { throw web.HttpError(404, "no note " + req.params["id"]) }
        res.json({"id": i, "text": notes[i]})
    })
    return app
}

define main() -> void {
    port := 3000
    if sys.getenv("PORT") != "" { port = Int(sys.getenv("PORT")) }
    make_app().listen(port)
}
)QWEB";
static const char* kWebView = R"QWEB(<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>{{ title }}</title>
  <link rel="stylesheet" href="/style.css">
</head>
<body>
  <main>
    <h1>{{ title }}</h1>
    <p>A Quirk web app. Next steps:</p>
    <ul>
      {% for note in notes %}<li>{{ note }}</li>{% end %}
    </ul>
    <p>The JSON API: <a href="/api/notes">/api/notes</a></p>
  </main>
</body>
</html>
)QWEB";
static const char* kWebCss = R"QWEB(body { font-family: system-ui, sans-serif; margin: 0; background: #f6f7f9; color: #1d2330; }
main { max-width: 40rem; margin: 3rem auto; padding: 0 1rem; }
h1 { font-size: 2rem; margin-bottom: .5rem; }
a { color: #2f6fe0; }
)QWEB";
static const char* kWebTest = R"QWEB(// Tests call the app without a network (web.TestClient).
use web
use test
use encoding.json
from myapp use { make_app }

define test_home_page() -> void {
    res := web.TestClient(make_app()).get("/")
    test.assert_eq(res.status_code, 200)
    test.assert_true(res.body.contains("<h1>myapp</h1>"))
}

define test_notes_api() -> void {
    c := web.TestClient(make_app())
    created := c.post_json("/api/notes", {"text": "hello"})
    test.assert_eq(created.status_code, 201)
    one: Map = json.loads(c.get("/api/notes/3").body)
    test.assert_eq(one["text"], "hello")
    test.assert_eq(c.get("/api/notes/99").status_code, 404)
}
)QWEB";

// `quirk new --live <name>`: a live app — index.html (the base page), the
// routes in router.qk, pages as structs in src/ (each with its template),
// the server in main.qk.
static const char* kLiveMain = R"QWEB(// myapp — a live app (quirk new --live). Run:  quirk run --watch main.qk
// index.html is the base page; src/ has the pages and components (struct + template).
use web
use sys
from router use { router }

define main() -> void {
    app := web.App()
    app.use(web.static("public"))
    app.mount("/", router)
    port := 3000
    if sys.getenv("PORT") != "" { port = Int(sys.getenv("PORT")) }
    app.listen(port)
}
)QWEB";
static const char* kLiveIndex = R"QWEB(<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>{{ title }}</title>
  <link rel="stylesheet" href="/style.css">
</head>
<body>
  <nav><a href="/" q-link>Home</a> <a href="/todos" q-link>Todos</a></nav>
  <main>
    <slot />
  </main>
</body>
</html>
)QWEB";
static const char* kLiveRouter = R"QWEB(// Every page of the app, in one place.
from live use { Router }
from src.home use { HomePage }
from src.todos use { TodoPage }

router = Router()

router.add("/", HomePage)
router.add("/todos", TodoPage)
)QWEB";
static const char* kLiveHome = R"QWEB(use live

struct HomePage : live.Page {
    count: Int

    define on_load(self) -> void {
        self.count = 0
    }

    define click(self) -> void {
        self.count = self.count + 1
    }

    define title(self) -> String {
        return "myapp"
    }

    define template(self) -> String {
        return r"""
            <h1>myapp</h1>
            <p>Clicked {{ count }} times</p>
            <button @click="click">Click me</button>
        """
    }
}
)QWEB";
static const char* kLiveTodos = R"QWEB(use live

struct TodoPage : live.Page {
    items: List
    draft: String

    define on_load(self) -> void {
        // Load from a database or an API here.
        self.items = ["Edit src/todos.qk", "Run quirk test"]
        self.draft = ""
    }

    define add(self) -> void {
        t := self.draft.trim()
        if t != "" { self.items.append(t) }
        self.draft = ""
    }

    define remove(self, index: Int) -> void {
        kept := []
        j := 0
        for it in self.items {
            if j != index { kept.append(it) }
            j = j + 1
        }
        self.items = kept
    }

    define title(self) -> String {
        return "Todos"
    }

    define template(self) -> String {
        return r"""
            <h1>Todos</h1>
            <input model="draft" placeholder="Something to do" @enter="add()">
            <button @click="add">Add</button>
            <ul>
              {% for i, item in items %}
                <TodoItem :text="item" :index="i" @remove="remove" />
              {% else %}
                <li>Nothing to do</li>
              {% end %}
            </ul>
        """
    }
}

// One line of the list, used in TodoPage's template as <TodoItem ... />.
struct TodoItem : live.Component {
    text: String
    index: Int

    define remove(self) -> void {
        self.emit("remove", self.index)
    }

    define template(self) -> String {
        return r"""<li>{{ text }} <button @click="remove" aria-label="Remove {{ text }}">×</button></li>"""
    }
}
)QWEB";
static const char* kLiveCss = R"QWEB(body { font-family: system-ui, sans-serif; max-width: 36rem; margin: 3rem auto; padding: 0 1rem; color: #1d2330; }
nav { display: flex; gap: 1rem; margin-bottom: 1rem; }
a { color: #2f6fe0; }
)QWEB";
static const char* kLiveTest = R"QWEB(// Tests drive the pages without a browser (live.TestSession).
use web
use live
use test
from router use { router }

define make_app() -> web.App {
    app := web.App()
    app.mount("/", router)
    return app
}

define test_home_page() -> void {
    s := live.TestSession(make_app())
    s.open("/")
    test.assert_true(s.html.contains("Clicked 0 times"))
    s.click("Click me")
    test.assert_true(s.html.contains("Clicked 1 times"))
}

define test_add_and_remove_a_todo() -> void {
    s := live.TestSession(make_app())
    s.open("/todos")
    s.submit("Something to do", "buy milk")
    test.assert_true(s.html.contains("<li>buy milk"))
    s.click("×")
    s.click("×")
    s.click("×")
    test.assert_true(s.html.contains("Nothing to do"))
}
)QWEB";

static std::string web_template(const char* text, const std::string& name) {
    std::string out = text, from = "myapp";
    for (size_t at = out.find(from); at != std::string::npos; at = out.find(from, at + name.size()))
        out.replace(at, from.size(), name);
    return out;
}

static int cmd_new(const std::vector<std::string>& argsIn) {
    bool web = false, live = false;
    std::vector<std::string> args;
    for (const auto& a : argsIn) {
        if (a == "--web") web = true;
        else if (a == "--live") live = true;
        else args.push_back(a);
    }
    if (args.empty()) {
        std::cerr << "new: need a project name\n";
        std::cerr << "  e.g. quirk new my-lib    (or: quirk new --web my-site, quirk new --live my-app)\n";
        return 1;
    }
    fs::path dir = args[0];
    if (fs::exists(dir)) {
        std::cerr << "new: '" << dir.string() << "' already exists\n";
        return 1;
    }
    std::string name = dir.filename().string();
    fs::create_directories(dir / "src");
    fs::create_directories(dir / "tests");
    if (live) {
        fs::create_directories(dir / "public");
        Manifest m;
        m.name = name;
        m.version = "0.1.0";
        m.license = "MIT";
        m.description = "A live web app";
        write_manifest((dir / "quirk.toml").string(), m);
        const std::string ext = quirk_src::preferred();
        { std::ofstream out(dir / ("main" + ext)); out << web_template(kLiveMain, name); }
        { std::ofstream out(dir / "index.html"); out << web_template(kLiveIndex, name); }
        { std::ofstream out(dir / ("router" + ext)); out << kLiveRouter; }
        { std::ofstream out(dir / "src" / ("home" + ext)); out << web_template(kLiveHome, name); }
        { std::ofstream out(dir / "src" / ("todos" + ext)); out << kLiveTodos; }
        { std::ofstream out(dir / "public" / "style.css"); out << kLiveCss; }
        { std::ofstream out(dir / "tests" / (name + "_test" + ext)); out << kLiveTest; }
        { std::ofstream out(dir / ".gitignore"); out << "packages/\n.venv/\n*.ll\n*.ast.log\n"; }
        std::cout << "Created Quirk live app '" << name << "' in " << dir.string() << "/\n"
                  << "  ├── quirk.toml\n"
                  << "  ├── main" << ext << "             the server\n"
                  << "  ├── index.html          the base page (<slot /> = the page)\n"
                  << "  ├── router" << ext << "           the pages, by path\n"
                  << "  ├── src/home" << ext << "         a page (live.Page) with its template\n"
                  << "  ├── src/todos" << ext << "        a page and a component (TodoItem)\n"
                  << "  ├── public/style.css    static files\n"
                  << "  ├── tests/" << name << "_test" << ext << "\n"
                  << "  └── .gitignore\n\n"
                  << "  cd " << dir.string() << "\n"
                  << "  quirk run --watch main" << ext << "    then open http://localhost:3000\n"
                  << "                             (--watch: restarts on every save, the page reloads)\n"
                  << "  quirk test\n";
        return 0;
    }
    if (web) {
        fs::create_directories(dir / "views");
        fs::create_directories(dir / "public");
        Manifest m;
        m.name = name;
        m.version = "0.1.0";
        m.license = "MIT";
        m.description = "A web app";
        write_manifest((dir / "quirk.toml").string(), m);
        const std::string ext = quirk_src::preferred();
        { std::ofstream out(dir / "src" / ("index" + ext)); out << web_template(kWebIndex, name); }
        { std::ofstream out(dir / "views" / "index.html"); out << web_template(kWebView, name); }
        { std::ofstream out(dir / "public" / "style.css"); out << kWebCss; }
        { std::ofstream out(dir / "tests" / (name + "_test" + ext)); out << web_template(kWebTest, name); }
        { std::ofstream out(dir / ".gitignore"); out << "packages/\n.venv/\n*.ll\n*.ast.log\n"; }
        std::cout << "Created Quirk web app '" << name << "' in " << dir.string() << "/\n"
                  << "  ├── quirk.toml\n"
                  << "  ├── src/index" << ext << "      routes and the server\n"
                  << "  ├── views/index.html  the page template\n"
                  << "  ├── public/style.css  static files\n"
                  << "  ├── tests/" << name << "_test" << ext << "\n"
                  << "  └── .gitignore\n\n"
                  << "  cd " << dir.string() << "\n"
                  << "  quirk run --watch src/index" << ext << "    then open http://localhost:3000\n"
                  << "                                  (--watch: restarts on every save)\n"
                  << "  quirk test\n";
        return 0;
    }

    Manifest m;
    m.name = name;
    m.version = "0.1.0";
    m.license = "MIT";
    m.description = "";
    write_manifest((dir / "quirk.toml").string(), m);

    {
        std::ofstream out(dir / "src" / ("index" + quirk_src::preferred()));
        out << "// " << name << " — Quirk package entry point\n\n"
            << "define hello(who: String) -> String {\n"
            << "    return \"Hello, \" + who + \"!\"\n"
            << "}\n\n"
            << "define main() -> void {\n"
            << "    print(hello(\"world\"))\n"
            << "}\n";
    }
    {
        std::ofstream out(dir / "tests" / (name + "_test" + quirk_src::preferred()));
        out << "use " << name << "\n"
            << "from " << name << " use { hello }\n\n"
            << "define main() -> void {\n"
            << "    print(hello(\"test\"))\n"
            << "}\n";
    }
    {
        std::ofstream out(dir / ".gitignore");
        out << "packages/\n"
            << ".venv/\n"
            << "*.ll\n"
            << "*.ast.log\n";
    }
    std::cout << "Created Quirk package '" << name << "' in " << dir.string() << "/\n"
              << "  ├── quirk.toml\n"
              << "  ├── src/index" << quirk_src::preferred() << "\n"
              << "  ├── tests/" << name << "_test" << quirk_src::preferred() << "\n"
              << "  └── .gitignore\n";
    return 0;
}

// Forward declaration so cmd_help can describe the full set of commands.
static void print_pm_help();
// Defined below in the dispatch section; used by help_for() to normalize
// short verb aliases (i/add/rm/un/up/ls) before matching.
static std::string canonicalize_verb(const std::string& v);

// Per-command help text. Returns empty string if `cmd` isn't recognized,
// in which case cmd_help falls back to the top-level summary.
static std::string help_for(const std::string& cmdIn) {
    // Accept short aliases (`quirk help i`, `quirk help rm`, …) by mapping
    // to the canonical verb name.
    const std::string cmd = canonicalize_verb(cmdIn);
    if (cmd == "run")
        return "quirk run [--watch] [<file.qk>] [args...]\n"
               "    Run a Quirk script. Equivalent to `quirk <file.qk>`. With no file, in a\n"
               "    project: its entry point (`entry` in quirk.toml, else src/index.qk).\n"
               "    --watch   run it again each time a project file changes (.qk .html .css\n"
               "              .js .toml): checked first — if it doesn't compile, the running\n"
               "              version keeps running. A live app's open tabs reload.\n";
    if (cmd == "bundle")
        return "quirk bundle <file.qk> [-o <dir>] [--docker] [--include <path>]...\n"
               "             [--copy <path>]... [--name \"My App\"] [--icon logo.png] [--windowed]\n"
               "    A folder to copy to a server (default: dist/), that runs there with\n"
               "    no Quirk installed: the app built to a native binary, the runtime\n"
               "    next to it, and the files a web / live app reads from its folder —\n"
               "    index.html, public/, static/, views/, templates/, a component's\n"
               "    .html next to its .qk — plus each --include. Never .db files, tests\n"
               "    or hidden folders. Run it from that folder: cd dist && ./app\n"
               "    --docker   also a Dockerfile (this machine's distribution and the\n"
               "               libraries the binary needs; it listens on 0.0.0.0)\n"
               "    --name     the program's name (Windows: \"My App.exe\"; elsewhere\n"
               "               my-app); with --icon, a desktop app: on Linux a\n"
               "               my-app.desktop launcher, on macOS My App.app\n"
               "    --icon     its icon, a PNG (256x256 is best): in the .exe on\n"
               "               Windows (needs rc.exe / llvm-rc), the .desktop's, the .app's\n"
               "    --windowed a window app: on Windows no console window with it\n"               "    --embed    the --include files built into the program (read from\n"
               "               there: fs, images, fonts, icons), not copied next to it\n"
               "    --copy     a file or folder copied next to it even with --embed (one\n"
               "               it runs or changes in place: a folder of extensions);\n"
               "               its site-packages left out (quirk install remakes them)\n"
               "    quirk build (no file) does this as quirk.toml's [build] says:\n"
               "      [build]\n"
               "      entry = \"main.qk\"   name = \"My App\"   icon = \"logo.png\"\n"
               "      windowed = true   include = [\"assets\"]   embed = true\n"
               "      copy = [\"extensions\"]\n"
               "      output = \"dist\"\n"
               "    Needs llc-14 and a C compiler where you bundle.\n";
    if (cmd == "eval" || cmd == "-c")
        return "quirk eval \"<code>\"\n"
               "    Wrap a one-liner in `define main() { ... }` and run it.\n"
               "    Short form: quirk -c \"<code>\"\n";
    if (cmd == "lsp")
        return "quirk lsp\n"
               "    The Quirk language server (quirk-ls, the stdlib's `ls` package), for an\n"
               "    editor to run: it talks the Language Server Protocol over stdin / stdout.\n"
               "    Diagnostics, hover, go to definition, the outline, completion, references\n"
               "    and rename, from this compiler. The same as `quirk module ls`.\n";
    if (cmd == "module" || cmd == "-m")
        return "quirk module <name> [args...]\n"
               "    Import the named module and call its `main()`.\n"
               "    Short form: quirk -m <name>\n";
    if (cmd == "install")
        return "quirk install [-r <file>] [-e <path>] [--dev] [--frozen] [--no-lock] [pkg ...]\n"
               "    Short aliases: quirk i, quirk add\n"
               "    Install dependencies. Specs can be:\n"
               "      <name>[@<range>]                resolved via registry\n"
               "      github.com/owner/repo[@ref]    direct git URL\n"
               "      <path>[@<version>]              local directory\n"
               "    -e <path>   editable (symlink) install\n"
               "    -r <file>   read deps from a manifest\n"
               "    --dev       also install [dev-deps]\n"
               "    --frozen    fail if quirk.lock is missing or out of date (CI)\n"
               "    --no-lock   don't read or write quirk.lock\n"
               "\n"
               "  quirk.lock is generated on first install and used on subsequent\n"
               "  runs to install the exact same versions across machines.\n";
    if (cmd == "upgrade")
        return "quirk upgrade [pkg ...]\n"
               "    Short alias: quirk up\n"
               "    Bump packages to the latest installed version (local) or\n"
               "    re-clone HEAD (git).\n";
    if (cmd == "remove" || cmd == "uninstall")
        return "quirk remove <pkg>[@<version>] ...\n"
               "    Short aliases: quirk rm, quirk un, quirk uninstall\n"
               "    Remove a package, or a specific version of it.\n";
    if (cmd == "list" || cmd == "packages")
        return "quirk list\n"
               "    Short aliases: quirk ls, quirk -p, quirk packages\n"
               "    Print installed packages with versions.\n";
    if (cmd == "show")
        return "quirk show <pkg|url> [--readme] [--no-readme] [--refresh]\n"
               "    Describe a package: version, latest published tag, description,\n"
               "    author, license, deps, then the start of its README. Works for\n"
               "    packages that aren't installed yet (looked up in the registry,\n"
               "    read from the repo's default branch).\n"
               "      --readme     print only the README, in full\n"
               "      --no-readme  skip the README\n"
               "      --refresh    re-fetch instead of using the 24h cache\n";
    if (cmd == "search")
        return "quirk search [<term>...] [--refresh]\n"
               "    List registry, stdlib and local-alias packages whose name or\n"
               "    description contains every term (case-insensitive). With no\n"
               "    terms, lists them all. Descriptions come from each package's\n"
               "    quirk.toml and are cached for 24h; --refresh re-fetches.\n"
               "    Then `quirk show <name>` for details.\n";
    if (cmd == "deps")
        return "quirk deps\n"
               "    Print installed packages as `name = \"version\"` lines.\n"
               "    Redirect into a manifest's [deps] block for reproducible installs.\n";
    if (cmd == "env")
        return "quirk env\n"
               "    Dump resolution context: QUIRK_HOME, install dir, stdlib,\n"
               "    user-global dir. Use to debug \"why isn't this resolving?\"\n";
    if (cmd == "sync")
        return "quirk sync [--no-venv] [--dev]\n"
               "    Bootstrap a clone: create ./.venv if missing, install every\n"
               "    dep from quirk.toml at the versions pinned in quirk.lock,\n"
               "    then print how to activate.\n"
               "    --no-venv  install into ./packages/ instead of a venv\n"
               "    --dev      also install [dev-deps]\n";
    if (cmd == "stdlib")
        return "quirk stdlib [version | path | list | show <mod>]\n"
               "    Introspect the bundled standard library.\n"
               "      version    print the stdlib version (= compiler version)\n"
               "      path       print the stdlib root directory\n"
               "      list       list modules with file counts (default)\n"
               "      show <m>   list .quirk files inside module <m>\n"
               "    The stdlib ships with the compiler; to upgrade it, upgrade\n"
               "    the compiler. See `quirk env` for stdlib path resolution.\n";
    if (cmd == "repl")
        return "quirk repl\n"
               "    Start an interactive Quirk shell. Expressions are evaluated\n"
               "    and printed; `x := ...` bindings persist across lines;\n"
               "    `define`/`struct`/`use` declarations accumulate in the session.\n"
               "    Multi-line input is detected via brace balance — keep typing\n"
               "    until braces close. Meta commands:\n"
               "      :quit / :q     exit\n"
               "      :reset         wipe the session\n"
               "      :state         print the assembled program\n"
               "      :help / :h     this list\n";
    if (cmd == "fmt")
        return "quirk fmt [--check|--stdout] [file ...]\n"
               "    Reformat Quirk source to a canonical style: 4-space indents\n"
               "    tracked from brace depth, single space around binary operators,\n"
               "    `, ` after commas, one trailing newline, no trailing whitespace.\n"
               "    String literals and `//` comments are preserved verbatim.\n"
               "    With no files, formats every .qk / .quirk file under the current directory.\n"
               "      --check    exit 1 if any file would change, list them (CI)\n"
               "      --stdout   print formatted output, don't modify files\n"
               "    Same rules as the VS Code formatter — CLI and editor agree.\n";
    if (cmd == "cache")
        return "quirk pkg cache list [<pkg>]\n"
               "    List versions cached at ~/.quirk/cache/ (cross-project).\n"
               "quirk pkg cache clean [<pkg>[@<ver>]]\n"
               "    Drop the whole cache, all versions of one package, or one version.\n"
               "quirk pkg cache dir\n"
               "    Print the cache root path.\n";
    if (cmd == "registry")
        return "quirk pkg registry list\n"
               "    Show known names (local aliases + cached registry).\n"
               "quirk pkg registry search <query>\n"
               "    Find a package by name or URL substring.\n"
               "quirk pkg registry add <name> <url>\n"
               "    Define a local alias so `quirk install <name>` works.\n"
               "quirk pkg registry remove <name>\n"
               "    Drop a local alias.\n"
               "quirk pkg registry update\n"
               "    Fetch the central registry index (cached at\n"
               "    ~/.quirk/registry-cache.toml).\n"
               "quirk pkg registry url [<url>]\n"
               "    Show or set the registry URL (~/.quirk/config.toml).\n";
    if (cmd == "init")
        return "quirk init [-y] [--bin | --lib]\n"
               "    Scaffold a quirk.toml plus src/index.qk and\n"
               "    tests/index_test.quirk stubs in the current directory.\n"
               "    The defaults give you a working `quirk run` and\n"
               "    `quirk test` immediately.\n"
               "\n"
               "    Flags:\n"
               "      -y / --yes   skip prompts, accept sensible defaults\n"
               "                   (dir name, MIT, git config for author/repo)\n"
               "      --bin        (default) scaffold src/index.qk with a\n"
               "                   `main()` entry — the binary shape\n"
               "      --lib        scaffold src/index.qk exposing a public\n"
               "                   function (no main) — the library shape\n";
    if (cmd == "register")
        return "quirk register [<alias>] [--local] [--dry-run] [--skip-checks]\n"
               "    Make THIS project installable by a short name: `quirk install\n"
               "    <alias>`. Reads `name` and `repository` from ./quirk.toml (with\n"
               "    no <alias>, uses the manifest name), saves the alias on this\n"
               "    machine, and opens a pull request adding it to the public\n"
               "    registry (github.com/quirk-pkg/registry, via the gh CLI; from a\n"
               "    fork if you can't push there). Once it's merged, the name\n"
               "    works for everyone.\n"
               "      --local        only save the alias on this machine\n"
               "      --dry-run      show the registry change; don't push or open the PR\n"
               "      --skip-checks  skip the `quirk pkg check` validation\n";
    if (cmd == "check")
        return "quirk pkg check\n"
               "    Validate ./quirk.toml + package layout. Reports manifest\n"
               "    issues, missing files, dirty git state, and runs a\n"
               "    type-check on the entry point.\n"
               "    Same checks run automatically before `quirk pkg register`.\n";
    if (cmd == "versions")
        return "quirk pkg versions <name|url> [--refresh]\n"
               "    List every published version (git tag) of a package.\n"
               "    Cached locally for 24h; --refresh re-queries the remote.\n"
               "    Tags marked [cached] are already in ~/.quirk/cache;\n"
               "    [active] is the one currently installed in this venv.\n";
    if (cmd == "release")
        return "quirk pkg release [--bump patch|minor|major] [--no-push]\n"
               "    Tag the current `version` in ./quirk.toml as `vX.Y.Z` and push.\n"
               "    Runs `quirk pkg check` first; refuses to tag if the working\n"
               "    tree is dirty or the tag already exists.\n"
               "    --bump <part>  bumps the version (and commits the bump) before tagging.\n"
               "    --no-push      tag locally, don't push.\n";
    if (cmd == "audit")
        return "quirk pkg audit [--refresh] [--severity low|moderate|high|critical]\n"
               "    Check installed packages against the registry's advisory list.\n"
               "    Reads quirk.lock if present (precise versions), else scans\n"
               "    packages/. Exit code 1 if any matching advisory is found.\n"
               "    --refresh   re-fetch the advisory list (default: 24h cache)\n"
               "    --severity  only report at or above this severity\n";
    if (cmd == "new")
        return "quirk new <name>\n"
               "    Scaffold a new package: <name>/quirk.toml, src/index.qk,\n"
               "    tests/, .gitignore.\n"
               "quirk new --web <name>\n"
               "    Scaffold a web app (the `web` package): routes and a JSON API in\n"
               "    src/index.qk, a page template in views/, static files in\n"
               "    public/, tests through web.TestClient.\n"
               "quirk new --live <name>\n"
               "    Scaffold a live app (the `live` package): index.html (the base\n"
               "    page), pages as structs in src/ with their templates, their paths\n"
               "    in router.qk, the server in main.qk, tests through live.TestSession.\n";
    if (cmd == "venv")
        return "quirk venv <path>                            create a venv (= `venv new`)\n"
               "quirk venv new <path>                        create a venv at <path>\n"
               "quirk venv list                              find venvs under cwd (alias: -l, --list)\n"
               "quirk venv info [<path>]                     print cfg + symlink health\n"
               "quirk venv repair [<path>]                   relink stdlib/binary, refresh cfg\n"
               "    Activate with `source <path>/bin/activate`, deactivate with `deactivate`.\n"
               "    Each venv records the compiler version that built it; `quirk env` warns\n"
               "    when an activated venv was built by a different compiler — run `repair`\n"
               "    after upgrading.\n";
    if (cmd == "version" || cmd == "--version")
        return "quirk version\n"
               "    Print the Quirk compiler version.\n";
    if (cmd == "help")
        return "quirk help [command]\n"
               "    Show overall help, or the help text for one command.\n";
    if (cmd == "pkg")
        return "quirk pkg <subcommand> [args...]\n"
               "    Group prefix for package operations:\n"
               "      install, upgrade, remove, list, show, deps, cache.\n"
               "    All also accepted without the `pkg` prefix; the `pkg`\n"
               "    form is the explicit, documented one.\n";
    if (cmd == "script")
        return "quirk script [<name>] [args...]\n"
               "    Run a named script from ./quirk.toml [scripts].\n"
               "    With no args: list available scripts.\n"
               "    `quirk run <name>` also works as long as <name> isn't a path.\n";
    if (cmd == "test" || cmd == "t")
        return "quirk test [--watch] [-k <name>] [-v] [<path>...]\n"
               "    Short alias: quirk t\n"
               "    Run the tests in *_test.qk files (default: ./tests, else the\n"
               "    current directory). Every `define test_*()` is a test and runs on\n"
               "    its own; optional setup() / teardown() run around each one. A\n"
               "    file with its own main() runs as one test. -k <name> runs only\n"
               "    tests whose name contains <name>. See `quirk test --help`.\n";
    if (cmd == "auth")
        return "quirk auth login                              GitHub device-flow login\n"
               "quirk auth status                             show stored token + scopes\n"
               "quirk auth logout                             forget the stored token\n"
               "    Stored at ~/.quirk/auth.toml (chmod 0600). Used by\n"
               "    `quirk pkg release` and any other operation that pushes\n"
               "    to GitHub. Token scope: public_repo (plus repo if you\n"
               "    have private packages).\n";
    if (cmd == "compiler")
        return "quirk compiler <subcommand> [flags]\n"
               "      version                  Print the running compiler version\n"
               "      check                    Check GitHub for a newer release\n"
               "      update                   Replace this compiler with the latest\n"
               "      install <vX.Y.Z>         Install a specific version\n"
               "      list                     List available releases\n"
               "      stdlib                   Show where the bundled stdlib lives\n"
               "      bump <part>              Bump QUIRK_VERSION (maintainers only)\n"
               "\n"
               "    Flags for install / update:\n"
               "      --global                 In a venv, target the global compiler\n"
               "                               (default: the active venv).\n"
               "      --with-extension         Also install the Quirk VSCode extension.\n"
               "      --no-extension           Skip the extension (default).\n"
               "      --force                  update: reinstall even when up to date.\n"
               "\n"
               "    `quirk compiler update` in a v2.2.14+ venv updates *only* that\n"
               "    venv; the global stays put. Use `--global` to flip the target.\n"
               "    Run `quirk venv repair` afterwards if you want to bump an existing\n"
               "    venv to a newly-installed global compiler.\n";
    if (cmd == "completion")
        return "quirk completion <bash|zsh|fish>\n"
               "    Emit a shell completion script to stdout. Install with:\n"
               "      bash: source <(quirk completion bash)\n"
               "      zsh:  source <(quirk completion zsh)\n"
               "      fish: quirk completion fish > ~/.config/fish/completions/quirk.fish\n"
               "    Tab-completes verbs, common flags, and known package names.\n";
    if (cmd == "resolve")
        return "quirk resolve <name>\n"
               "    Print the canonical source-file path that `use <name>`\n"
               "    would import in the current environment, or an error\n"
               "    if it can't be found. Used by the LSP for go-to-def\n"
               "    on a `use` statement.\n";
    return "";
}

static int cmd_help(const std::vector<std::string>& args) {
    if (args.empty()) { print_pm_help(); return 0; }
    std::string detail = help_for(args[0]);
    if (detail.empty()) {
        std::cerr << "help: unknown command '" << args[0] << "'\n";
        print_pm_help();
        return 1;
    }
    std::cout << detail;
    return 0;
}

static void print_pm_help() {
    std::cout <<
        "Quirk — language toolchain & package manager\n"
        "\n"
        "Usage:  quirk <command> [options] [args...]\n";
    std::string section;
    for (const auto& c : cli_commands()) {
        if (!*c.usage && !*c.desc) continue;           // unlisted
        if (section != c.section) {
            section = c.section;
            std::cout << "\n" << section;
            if (section == "PACKAGES") std::cout << std::string(44, ' ') << "(see also: `quirk pkg help`)";
            std::cout << "\n";
        }
        std::string usage = c.usage;
        std::string line = "  " + usage + std::string(usage.size() < 32 ? 32 - usage.size() : 1, ' ') + c.desc;
        if (*c.aliases) {
            std::string desc = c.desc;
            size_t cols = 0;                           // display width (UTF-8 aware)
            for (unsigned char ch : desc) cols += (ch & 0xC0) != 0x80;
            line += std::string(cols < 28 ? 28 - cols : 1, ' ') + "(alias: " + c.aliases + ")";
        }
        std::cout << line << "\n";
    }
    std::cout <<
        "\n"
        "TIPS\n"
        "  • `quirk help <cmd>` for detailed per-command help, e.g. `quirk help compiler`.\n"
        "  • Unknown commands get a typo suggestion (`quirk insatll` → install).\n"
        "  • All commands accept --verbose / --quiet / -h.\n"
        "\n"
        "RUN FLAGS  (apply to `quirk run` and bare `quirk <file>`)\n"
        "  --check                         Type-check only, no codegen / run\n"
        "  --debug                         Step through under the (qdb) prompt\n"
        "  -O0..-O3                        LLVM optimisation level (default -O1)\n"
        "  --release                       Same as -O2\n"
        "  -o <file>                       Compile to a native binary at <file>\n"
        "  --build                         Build into the AOT cache without running\n"
        "  --no-cache / --no-aot           Skip the bitcode / native-binary cache\n"
        "  --emit-ir / --emit-ast / -v     Diagnostics + IR / AST dumps\n"
        "\n"
        "ENVIRONMENT\n"
        "  QUIRK_HOME                      Stdlib / venv location (auto-detected)\n"
        "  QUIRK_NO_UPDATE_CHECK=1         Suppress the once-per-day update notice\n"
        "  QUIRK_NO_AOT=1                  Disable the native-binary cache (always JIT)\n"
        "  NO_COLOR=1                      Disable ANSI colors\n"
        "\n"
        "Specs:  <name>[@<ver>]                  resolved via registry/aliases\n"
        "        github.com/owner/repo[@<ref>]   direct git URL\n"
        "        ./path/to/lib[@<ver>]           local directory (snapshot)\n";
}

// Map a short verb to its canonical name. npm/cargo-style aliases so users
// can type `quirk i slug` instead of `quirk install slug`. Identity for
// anything that isn't an alias. Always run on the verb string *before*
// is_subcommand/is_pkg_subcommand and the dispatch chain.
// Levenshtein distance for typo suggestions. Self-contained copy
// (Sema has its own) so we don't pull a translation-unit dependency.
static size_t verb_edit_distance(const std::string& a, const std::string& b) {
    if (a.empty()) return b.size();
    if (b.empty()) return a.size();
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) prev[j] = j;
    for (size_t i = 1; i <= a.size(); i++) {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); j++) {
            size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

// Closest-known verb to `q`, or empty if nothing is within typo range.
// Cutoff matches Sema's: 1 edit for short queries, 2 for longer ones.
static std::string suggest_known_verb(const std::string& q) {
    static const std::vector<std::string> known = cli_listed_verbs();
    if (q.empty()) return "";
    const size_t cutoff = q.size() <= 4 ? 1 : 2;
    std::pair<size_t, std::string> best{cutoff + 1, ""};
    for (const auto& candidate : known) {
        size_t d = verb_edit_distance(q, candidate);
        if (d <= cutoff && d < best.first) best = {d, candidate};
    }
    return best.second;
}

static std::string canonicalize_verb(const std::string& v) {
    static const std::map<std::string, std::string> aliases = {
        // Package verbs
        {"i",         "install"},   // npm i
        {"add",       "install"},   // cargo add / uv add — friendlier verb
        {"rm",        "remove"},    // Unix-y
        {"un",        "remove"},    // npm un
        {"uninstall", "remove"},
        {"up",        "upgrade"},   // npm up
        {"ls",        "list"},      // Unix / npm ls
        // Top-level shortcuts for high-frequency verbs
        {"r",         "run"},       // npm r, cargo r
        {"t",         "test"},      // cargo t, npm t
        {"h",         "help"},      // standard help shortcut
        {"-h",        "help"},
        {"--help",    "help"},
        {"--version", "version"},
    };
    auto it = aliases.find(v);
    return it != aliases.end() ? it->second : v;
}

// Subcommands the package-manager group accepts (`quirk pkg <sub>`).
static bool is_pkg_subcommand(const std::string& arg) {
    std::string c = canonicalize_verb(arg);
    return c == "install" || c == "upgrade" || c == "remove" ||
           c == "list" || c == "packages" ||
           c == "show" || c == "search" || c == "deps" || c == "cache" ||
           c == "registry" || c == "register" || c == "check" ||
           c == "versions" || c == "release" || c == "audit";
}

// Top-level subcommand verbs (and not a path).
static bool is_subcommand(const std::string& argIn) {
    // Run the canonicalizer first so short aliases (r/t/h/i/ls/...) are
    // recognised here. Without this, `quirk r main.quirk` falls through
    // to the implicit-run path and tries to open a file literally named
    // "r" — surfaces as "Could not open module 'r'".
    const std::string arg = canonicalize_verb(argIn);
    return is_pkg_subcommand(arg) || cli_find(arg) != nullptr;
}

// Drop argv[1] (a verb) and shift everything left. argc decreases by 1.
// Used by `run` and the `-m`/`-c` aliases: after the shift, main() sees a
// plain `quirk <something>` invocation and runs its normal compile path.
// The program `quirk run` runs with no file named: the project's entry
// point — `entry` in ./quirk.toml, else src/index.qk (or .quirk), what
// `quirk init` makes and `quirk check` checks — or "" outside a project.
static std::string project_run_entry() {
    if (!fs::exists("quirk.toml")) return "";
    Manifest m;
    if (read_manifest("quirk.toml", m) && !m.entry.empty()) return m.entry;
    for (const auto& v : quirk_src::variants("src/index"))
        if (fs::exists(v)) return v;
    return "";
}

// `quirk run [flags]` with no file: the verb's slot becomes the project's
// entry, put after the flags (`quirk --watch src/index.qk`). False outside
// a project.
static bool run_project_entry(int argc, char** argv) {
    static std::string entry;
    entry = project_run_entry();
    if (entry.empty()) return false;
    for (int i = 1; i < argc - 1; i++) argv[i] = argv[i + 1];
    argv[argc - 1] = const_cast<char*>(entry.c_str());
    return true;
}

static void shift_argv(int& argc, char** argv) {
    for (int i = 1; i < argc - 1; i++) argv[i] = argv[i + 1];
    argv[argc - 1] = nullptr;
    argc--;
}

// Top-level dispatch. Returns true if we handled the command and main()
// should exit; returns the exit code via `outRc`. Returns false to let
// the rest of main() proceed (i.e. it's a script run, not a PM command).
// `argc` is taken by reference so commands like `run` and the `-m`/`-c`
// aliases can rewrite argv before letting main() carry on.
inline bool dispatch(int& argc, char** argv, int& outRc) {
    if (argc < 2) return false;
    std::string first = argv[1];

    // Standalone top-level flags.
    if (first == "--version" || (argc == 2 && first == "-v")) {
        outRc = cmd_version();
        return true;
    }
    if (first == "-p" || first == "--packages") {
        outRc = cmd_list();
        return true;
    }
    if (first == "--help" || first == "-h") {
        print_pm_help();
        outRc = 0;
        return true;
    }

    // `quirk -c "<code>"` is an alias for `quirk eval`.
    // `quirk -m <name>`    is an alias for `quirk module`.
    if (first == "-c" || first == "-m") {
        std::vector<std::string> rest;
        for (int i = 2; i < argc; i++) rest.emplace_back(argv[i]);
        outRc = (first == "-c") ? cmd_eval(rest) : cmd_module(rest);
        return true;
    }

    // `quirk bundle <file>`: the compiler's own (main() reads "bundle").
    if (first == "bundle") {
        if (argc >= 3 && (std::string(argv[2]) == "-h" || std::string(argv[2]) == "--help")) {
            std::cout << help_for("bundle");
            outRc = 0; return true;
        }
        return false;
    }

    if (!is_subcommand(first)) {
        // Not a known verb — but if it's a typo of one, surface a
        // suggestion before main() falls into "open module" mode and
        // produces a less helpful error message. Only fire when the
        // input doesn't look like a path (no slash, no dot extension)
        // so genuine file paths fall through unchanged.
        bool looksLikeFile = first.find('/') != std::string::npos ||
                             first.find('.') != std::string::npos;
        if (!looksLikeFile && !first.empty() && first[0] != '-') {
            std::string sugg = suggest_known_verb(first);
            if (!sugg.empty()) {
                std::cerr << "quirk: unknown command '" << first << "'\n"
                          << "    " << log::dim("did you mean `quirk " + sugg + "`?") << "\n";
                outRc = 1; return true;
            }
        }
        return false;
    }

    // Canonicalize short aliases so the rest of dispatch only sees the
    // long-form names (`run`, `test`, `help`, …). `quirk r foo.quirk`
    // then hits the same path as `quirk run foo.quirk`.
    first = canonicalize_verb(first);

    // `quirk run <file>` — strip the verb and let main() take over.
    // If <file> isn't a path that exists, fall through to a script lookup
    // in ./quirk.toml so `quirk run test` works for a named script.
    if (first == "run") {
        if (argc >= 3 && (std::string(argv[2]) == "-h" || std::string(argv[2]) == "--help")) {
            std::cout << help_for("run");
            outRc = 0; return true;
        }
        if (argc < 3) {
            if (run_project_entry(argc, argv)) return false;
            std::cerr << "run: need a filename or script name\n";
            outRc = 1; return true;
        }
        // Locate the first positional after `run`. Flags like
        // `--emit-ast` / `-v` shouldn't be mistaken for the script
        // name — without this, `quirk run --emit-ast foo.quirk`
        // resolved `--emit-ast` to a quirk.toml [scripts] entry and
        // bailed with "no quirk.toml here".
        int firstPos = 2;
        while (firstPos < argc && argv[firstPos][0] == '-') firstPos++;
        if (firstPos >= argc) {
            // All-flags `run` (e.g. `quirk run --list`). The `--list`
            // shortcut is handled by stepping back to argv[2].
            if (argc > 2 && (std::string(argv[2]) == "-l"
                          || std::string(argv[2]) == "--list")) {
                outRc = cmd_script({});
                return true;
            }
            if (run_project_entry(argc, argv)) return false;
            std::cerr << "run: no script or filename given\n";
            outRc = 1; return true;
        }
        std::string target = argv[firstPos];
        if (target == "-l" || target == "--list") {
            outRc = cmd_script({});
            return true;
        }
        // Bare name (no path, no extension) and no file on disk —
        // treat as a `[scripts]` entry in quirk.toml.
        if (!fs::exists(target) && target.find('/') == std::string::npos
                                && target.find('.') == std::string::npos) {
            std::vector<std::string> sa;
            for (int i = firstPos; i < argc; i++) sa.emplace_back(argv[i]);
            outRc = cmd_script(sa);
            return true;
        }
        shift_argv(argc, argv);
        return false;
    }

    std::vector<std::string> rest;
    for (int i = 2; i < argc; i++) rest.emplace_back(argv[i]);

    // Pull `--verbose` / `--quiet` / `-q` out of the args before subcommands
    // see them — they're global to every PM verb. (`-v` is taken: it means
    // `--version` when alone, and the compiler's own verbose otherwise.)
    {
        std::vector<std::string> filtered;
        for (auto& a : rest) {
            if (a == "--verbose")            log::verbose_flag() = true;
            else if (a == "--quiet" || a == "-q") log::quiet_flag()   = true;
            else                             filtered.push_back(a);
        }
        rest.swap(filtered);
    }

    // `quirk pkg <subcommand>` — re-target the dispatch so the rest works
    // the same as the flat form (kept for back-compat: `quirk install ...`).
    // Canonicalize short aliases (i/add/rm/un/up/ls) up-front so the rest
    // of the dispatch only needs to know about canonical verbs.
    std::string verb = canonicalize_verb(first);
    std::vector<std::string> verbArgs = rest;
    // `quirk <cmd> -h` / `--help` shows that command's help, for every
    // command — `quirk new --help` used to scaffold a package named
    // "--help", and `quirk init --help` wrote a quirk.toml.
    if (!verbArgs.empty() && (verbArgs[0] == "-h" || verbArgs[0] == "--help") && verb != "pkg") {
        std::string detail = help_for(verb);
        if (!detail.empty()) { std::cout << detail; outRc = 0; return true; }
    }
    if (const CliCommand* c = cli_find(verb); c && *c->replacedBy && !log::quiet_flag())
        std::cerr << log::dim("note: `quirk " + verb + "` is now `quirk " + c->replacedBy
                              + "` (the old spelling still works)") << "\n";
    if (verb == "pkg") {
        if (rest.empty() || rest[0] == "help" || rest[0] == "--help" || rest[0] == "-h") {
            std::cout <<
                "Package management — short forms in the left column, long forms on the right:\n"
                "  i, add        install [spec ...]            (aliases: install)\n"
                "  up            upgrade [pkg ...]             (aliases: upgrade)\n"
                "  rm, un        remove <pkg>[@<ver>] ...      (aliases: remove, uninstall)\n"
                "  ls            list                          (aliases: list, -l, --list, -p)\n"
                "  show <pkg>    detailed package info\n"
                "  versions <name>   list every published tag  (alias: -l on a name)\n"
                "  deps          print deps in installable form\n"
                "  audit         check installed pkgs against advisories\n"
                "  cache         list|clean|dir                cross-project cache\n"
                "  registry      list|search|add|remove|update|url\n"
                "  register      register this project for short-name install\n"
                "  release       [--bump patch|minor|major]    tag + push\n"
                "\n"
                "Specs can be:\n"
                "  <name>[@<ver>]                  resolved via registry/aliases\n"
                "  github.com/owner/repo[@<ref>]   direct git URL\n"
                "  <path>[@<ver>]                  local directory (snapshot)\n"
                "\n"
                "Global flags (any pkg command):\n"
                "  --verbose                 extra detail (URLs, paths, cache hits)\n"
                "  --quiet, -q               suppress per-step output; errors only\n"
                "  NO_COLOR / FORCE_COLOR    env vars override color auto-detection\n"
                "\n"
                "Every verb also works flat (no `pkg` prefix), e.g.\n"
                "`quirk i slug` ≡ `quirk install slug` ≡ `quirk pkg install slug`.\n";
            outRc = 0; return true;
        }
        // Shortcut: `quirk pkg -l` / `quirk pkg --list` == `quirk pkg list`.
        if (rest[0] == "-l" || rest[0] == "--list") {
            verb = "list";
            verbArgs.clear();
        } else if (!is_pkg_subcommand(rest[0])) {
            std::cerr << "pkg: unknown subcommand '" << rest[0] << "'\n";
            std::string sugg = suggest_known_verb(rest[0]);
            if (!sugg.empty())
                std::cerr << "    " << log::dim("did you mean `quirk pkg " + sugg + "`?") << "\n";
            else
                std::cerr << "    " << log::dim("run `quirk pkg help` for the full list") << "\n";
            outRc = 1; return true;
        } else {
            verb = canonicalize_verb(rest[0]);
            verbArgs.assign(rest.begin() + 1, rest.end());
        }
    }

    if (verb == "install")           outRc = cmd_install(verbArgs);
    else if (verb == "upgrade")      outRc = cmd_upgrade(verbArgs);
    else if (verb == "remove" ||
             verb == "uninstall")    outRc = cmd_remove(verbArgs);
    else if (verb == "list" ||
             verb == "packages")     outRc = cmd_list();
    else if (verb == "show")         outRc = cmd_show(verbArgs);
    else if (verb == "search")       outRc = cmd_search(verbArgs);
    else if (verb == "init")         outRc = cmd_init(verbArgs);
    else if (verb == "new")          outRc = cmd_new(verbArgs);
    else if (verb == "venv")         outRc = cmd_venv(verbArgs);
    else if (verb == "version")      outRc = cmd_version();
    else if (verb == "eval")         outRc = cmd_eval(verbArgs);
    else if (verb == "module")       outRc = cmd_module(verbArgs);
    else if (verb == "lsp") {
        // `quirk lsp`: the Quirk language server (the stdlib's `ls`, quirk-ls),
        // for an editor to run and talk to over stdin / stdout (7.81.0).
        std::vector<std::string> a{"ls"};
        a.insert(a.end(), verbArgs.begin(), verbArgs.end());
        outRc = cmd_module(a);
    }
    else if (verb == "resolve")      outRc = cmd_resolve(verbArgs);
    else if (verb == "deps")         outRc = cmd_deps();
    else if (verb == "env")          outRc = cmd_env();
    else if (verb == "cache")        outRc = cmd_cache(verbArgs);
    else if (verb == "registry")     outRc = cmd_registry(verbArgs);
    else if (verb == "register")     outRc = cmd_register(verbArgs);
    else if (verb == "check") {
        // `quirk check <file.quirk>` → typecheck source (v5.3.9+).
        // `quirk check` (no args) → validate ./quirk.toml (existing).
        bool isSourceCheck = !verbArgs.empty() && quirk_src::is_source(verbArgs[0]);
        outRc = isSourceCheck ? cmd_typecheck(verbArgs) : cmd_check(verbArgs);
    }
    else if (verb == "versions")     outRc = cmd_versions(verbArgs);
    else if (verb == "release")      outRc = cmd_release(verbArgs);
    else if (verb == "bump-compiler") outRc = cmd_bump_compiler(verbArgs);
    else if (verb == "compiler")     outRc = cmd_compiler(verbArgs);
    else if (verb == "auth")         outRc = cmd_auth(verbArgs);
    else if (verb == "completion")   outRc = cmd_completion(verbArgs);
    else if (verb == "audit")        outRc = cmd_audit(verbArgs);
    else if (verb == "script")       outRc = cmd_script(verbArgs);
    else if (verb == "sync")         outRc = cmd_sync(verbArgs);
    else if (verb == "fmt")          outRc = cmd_fmt(verbArgs);
    else if (verb == "doc")          outRc = cmd_doc(verbArgs);
    else if (verb == "repl")         outRc = cmd_repl(verbArgs);
    else if (verb == "test")         outRc = cmd_test(verbArgs);
    else if (verb == "stdlib")       outRc = cmd_stdlib(verbArgs);
    else if (verb == "help")         outRc = cmd_help(verbArgs);
    else if (verb == "explain")      outRc = cmd_explain(verbArgs);
    else if (verb == "watch")        outRc = cmd_watch(verbArgs);
    else {
        // Unknown verb. Before dumping the full help, try a typo
        // suggestion — `quirk insatll foo` is almost certainly meant
        // as `quirk install foo`, and a one-line hint reads better
        // than a 40-line help dump.
        std::string sugg = suggest_known_verb(verb);
        if (!sugg.empty()) {
            std::cerr << "quirk: unknown command '" << verb << "'\n"
                      << "    " << log::dim("did you mean `quirk " + sugg + "`?") << "\n";
        } else {
            std::cerr << "quirk: unknown command '" << verb << "'\n"
                      << "    " << log::dim("run `quirk help` for the full list") << "\n";
        }
        outRc = 1;
    }
    return true;
}

}  // namespace qpm
