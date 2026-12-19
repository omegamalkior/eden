// SPDX-License-Identifier: GPL-3.0-or-later
//
// Custom build addition, not part of official Eden.
//
// Generic "aspect sync" for ultrawide / aspect mods. While a game runs, a value derived from the
// render area aspect (or the Aspect Ratio setting) is written into the mod's data in guest memory,
// so the game's view follows window resizes, fullscreen, setting changes and save state loads
// (memory is compared with the wanted values on every tick and rewritten if they differ).
// Optionally the same values are written into the mod's pchtxt / ips files so the next boot starts
// with the right ratio.
//
// What to write, and where, comes from JSON descriptor files (format: aspect_sync/README.md):
//   1. <folder of eden.exe>/aspect_sync/*.json     defaults shipped with this build
//   2. <Eden user folder>/aspect_sync/*.json       user files (same file name replaces a default)
//   3. <load dir>/<title id>/<mod>/aspect_sync.json  travels with the mod (applies to that mod)
// Descriptors are read again on every game boot; the ones that match the title are logged.
//
// Turned off with the setting mod_aspect_sync (Graphics tab; [Renderer] mod_aspect_sync=false).
// Hooks into Eden: one Setting in common/settings.h (+ its label in shared_translation.cpp), two
// calls in yuzu/main_window.cpp (Install, BeforeBoot), the two files and the default descriptor
// copy step in yuzu/CMakeLists.txt.

#include "yuzu/mod_aspect_sync.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <QCoreApplication>
#include <QEvent>
#include <QScreen>
#include <QTimer>
#include <QWidget>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "yuzu/bootmanager.h"

namespace ModAspectSync {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using json = nlohmann::json;

constexpr int kTickMs = 250;
constexpr auto kScanInterval = std::chrono::seconds(1);
constexpr u64 kPageSize = 0x1000;
constexpr u64 kMaxUnmappedRun = 256; // a scan stops after 1 MiB of unmapped pages

// ---------------------------------------------------------------------------------------------
// Small helpers

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Case-insensitive glob with '*' and '?'.
bool Glob(std::string_view pat, std::string_view str) {
    size_t p = 0, s = 0, star = std::string_view::npos, mark = 0;
    const auto eq = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
    };
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || (pat[p] != '*' && eq(pat[p], str[s])))) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') {
        ++p;
    }
    return p == pat.size();
}

// Accepts a JSON number or a string ("0x630", "1584", "16:9").
std::optional<double> Number(const json& j) {
    if (j.is_number()) {
        return j.get<double>();
    }
    if (!j.is_string()) {
        return std::nullopt;
    }
    const std::string s = j.get<std::string>();
    try {
        if (const auto colon = s.find(':'); colon != std::string::npos) {
            const double w = std::stod(s.substr(0, colon));
            const double h = std::stod(s.substr(colon + 1));
            return h != 0.0 ? std::optional<double>(w / h) : std::nullopt;
        }
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            return static_cast<double>(std::stoull(s.substr(2), nullptr, 16));
        }
        return std::stod(s);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<u64> Address(const json& j) {
    if (j.is_number_integer()) {
        return j.get<u64>();
    }
    if (!j.is_string()) {
        return std::nullopt;
    }
    std::string s = j.get<std::string>();
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2);
    }
    try {
        size_t used = 0;
        const u64 v = std::stoull(s, &used, 16);
        return used == s.size() ? std::optional<u64>(v) : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

// "E0 07 40 AD ?? 1C" -> bytes with wildcards.
std::optional<std::vector<std::optional<u8>>> Signature(const std::string& text) {
    std::vector<std::optional<u8>> out;
    std::string tok;
    const auto flush = [&]() -> bool {
        while (!tok.empty()) {
            const std::string b = tok.substr(0, 2);
            tok.erase(0, std::min<size_t>(2, tok.size()));
            if (b == "??" || b == "?") {
                out.emplace_back(std::nullopt);
            } else if (b.size() == 2 && std::isxdigit(static_cast<unsigned char>(b[0])) &&
                       std::isxdigit(static_cast<unsigned char>(b[1]))) {
                out.emplace_back(static_cast<u8>(std::stoul(b, nullptr, 16)));
            } else {
                return false;
            }
        }
        return true;
    };
    for (char c : text) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!flush()) {
                return std::nullopt;
            }
        } else {
            tok += c;
        }
    }
    if (!flush() || out.empty()) {
        return std::nullopt;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Value expressions: numbers, k, aspect, + - * / ( ), min(a,b), max(a,b), abs(x), round(x),
// floor(x), ceil(x).

class Expr {
public:
    Expr(std::string_view text, double k, double aspect) : s{text}, k{k}, aspect{aspect} {}

    std::optional<double> Eval() {
        const double v = Sum();
        Skip();
        if (!ok || pos != s.size() || !std::isfinite(v)) {
            return std::nullopt;
        }
        return v;
    }

private:
    void Skip() {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
            ++pos;
        }
    }
    bool Eat(char c) {
        Skip();
        if (pos < s.size() && s[pos] == c) {
            ++pos;
            return true;
        }
        return false;
    }
    double Sum() {
        double v = Product();
        while (ok) {
            if (Eat('+')) {
                v += Product();
            } else if (Eat('-')) {
                v -= Product();
            } else {
                break;
            }
        }
        return v;
    }
    double Product() {
        double v = Unary();
        while (ok) {
            if (Eat('*')) {
                v *= Unary();
            } else if (Eat('/')) {
                v /= Unary();
            } else {
                break;
            }
        }
        return v;
    }
    double Unary() {
        if (Eat('-')) {
            return -Unary();
        }
        if (Eat('+')) {
            return Unary();
        }
        return Primary();
    }
    double Primary() {
        Skip();
        if (Eat('(')) {
            const double v = Sum();
            if (!Eat(')')) {
                ok = false;
            }
            return v;
        }
        if (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.')) {
            size_t end = pos;
            while (end < s.size() && (std::isalnum(static_cast<unsigned char>(s[end])) ||
                                      s[end] == '.')) {
                ++end;
            }
            try {
                size_t used = 0;
                const std::string num{s.substr(pos, end - pos)};
                const double v = std::stod(num, &used);
                if (used != num.size()) {
                    ok = false;
                }
                pos = end;
                return v;
            } catch (...) {
                ok = false;
                return 0.0;
            }
        }
        size_t end = pos;
        while (end < s.size() && (std::isalpha(static_cast<unsigned char>(s[end])) || s[end] == '_')) {
            ++end;
        }
        const std::string name = Lower(std::string{s.substr(pos, end - pos)});
        pos = end;
        if (name == "k") {
            return k;
        }
        if (name == "aspect") {
            return aspect;
        }
        if (!Eat('(')) {
            ok = false;
            return 0.0;
        }
        const double a = Sum();
        double b = 0.0;
        if (name == "min" || name == "max") {
            if (Eat(',')) {
                b = Sum();
            } else {
                ok = false;
            }
        }
        if (!Eat(')')) {
            ok = false;
        }
        if (name == "min") {
            return std::min(a, b);
        }
        if (name == "max") {
            return std::max(a, b);
        }
        if (name == "abs") {
            return std::abs(a);
        }
        if (name == "round") {
            return std::round(a);
        }
        if (name == "floor") {
            return std::floor(a);
        }
        if (name == "ceil") {
            return std::ceil(a);
        }
        ok = false;
        return 0.0;
    }

    std::string_view s;
    size_t pos{};
    double k;
    double aspect;
    bool ok{true};
};

// ---------------------------------------------------------------------------------------------
// Descriptors

enum class Type { F32, F64, U8, U16, U32, S32, U64 };

std::optional<Type> ParseType(const json& j) {
    const std::string t = Lower(j.is_string() ? j.get<std::string>() : std::string("f32"));
    if (t == "f32" || t == "float") return Type::F32;
    if (t == "f64" || t == "double") return Type::F64;
    if (t == "u8") return Type::U8;
    if (t == "u16") return Type::U16;
    if (t == "u32") return Type::U32;
    if (t == "s32" || t == "i32") return Type::S32;
    if (t == "u64") return Type::U64;
    return std::nullopt;
}

std::vector<u8> Encode(Type type, double v) {
    std::vector<u8> out;
    const auto put = [&out](const auto x) {
        const auto* p = reinterpret_cast<const u8*>(&x);
        out.assign(p, p + sizeof(x));
    };
    switch (type) {
    case Type::F32:
        put(static_cast<float>(v));
        break;
    case Type::F64:
        put(v);
        break;
    case Type::U8:
        put(static_cast<u8>(std::llround(v)));
        break;
    case Type::U16:
        put(static_cast<u16>(std::llround(v)));
        break;
    case Type::U32:
        put(static_cast<u32>(std::llround(v)));
        break;
    case Type::S32:
        put(static_cast<s32>(std::llround(v)));
        break;
    case Type::U64:
        put(static_cast<u64>(std::llround(v)));
        break;
    }
    return out;
}

struct Value {
    u64 at{};
    Type type{Type::F32};
    std::string expr;
};

struct PatchFile {
    std::string path; // relative to the mod folder
    bool ips{};
    std::vector<Value> values; // pchtxt: "at" is the line's address; ips: the patched offset
    std::string comment_starts_with;
    std::string comment_text; // {k} and {aspect} are replaced (5 decimals)
};

struct Descriptor {
    std::string name;
    fs::path source;
    std::vector<u64> title_ids;
    std::vector<std::string> mods; // empty = any
    fs::path own_mod_dir;          // set for descriptors inside a mod folder
    double base{16.0 / 9.0};
    double min_k{0.0};
    double max_k{1e9};
    double snap{0.0};
    std::map<u32, double> presets; // Settings::AspectRatio value -> fixed k
    // memory location
    std::string search_from{"code_start"};
    std::optional<u64> page_offset;
    std::optional<u64> offset;
    std::vector<std::optional<u8>> signature;
    std::vector<u64> pointer_chain;
    u64 max_scan{0x40000000};
    double settle_s{0.0};
    std::vector<Value> values;
    std::vector<PatchFile> files;
    bool files_before_boot{true};

    // runtime
    u64 block{};
    Clock::time_point found_at{};
    Clock::time_point next_scan{};
    double last_file_k{-1.0};
};

bool ParseValues(const json& arr, std::vector<Value>& out, bool address_is_hex_text) {
    if (!arr.is_array()) {
        return false;
    }
    for (const auto& v : arr) {
        Value val;
        std::optional<u64> at;
        if (address_is_hex_text) {
            at = Address(v.value("at", json()));
        } else if (const auto n = v.contains("at") ? Number(v["at"]) : std::nullopt; n && *n >= 0) {
            at = static_cast<u64>(*n);
        }
        const auto type = ParseType(v.value("type", json("f32")));
        if (!at || !type || !v.contains("value")) {
            return false;
        }
        val.at = *at;
        val.type = *type;
        val.expr = v["value"].is_string() ? v["value"].get<std::string>()
                                          : fmt::format("{}", v["value"].get<double>());
        if (!Expr(val.expr, 1.0, 16.0 / 9.0).Eval()) {
            return false;
        }
        out.push_back(std::move(val));
    }
    return true;
}

std::optional<Descriptor> Parse(const fs::path& file, std::string& error) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        error = "cannot open";
        return std::nullopt;
    }
    json j;
    try {
        j = json::parse(in, nullptr, true, true);
    } catch (const std::exception& e) {
        error = e.what();
        return std::nullopt;
    }
    if (!j.is_object()) {
        error = "not a JSON object";
        return std::nullopt;
    }
    Descriptor d;
    d.source = file;
    d.name = j.value("name", file.stem().string());

    json ids = j.contains("title_ids") ? j["title_ids"] : j.value("title_id", json{});
    if (!ids.is_array()) {
        ids = json::array({ids});
    }
    for (const auto& id : ids) {
        if (const auto v = Address(id)) {
            d.title_ids.push_back(*v);
        }
    }
    if (d.title_ids.empty()) {
        error = "no title_ids";
        return std::nullopt;
    }
    if (j.contains("mods") && j["mods"].is_array()) {
        for (const auto& m : j["mods"]) {
            if (m.is_string()) {
                d.mods.push_back(m.get<std::string>());
            }
        }
    }

    const json r = j.value("ratio", json::object());
    if (r.contains("base")) d.base = Number(r["base"]).value_or(0.0);
    if (r.contains("min")) d.min_k = Number(r["min"]).value_or(d.min_k);
    if (r.contains("max")) d.max_k = Number(r["max"]).value_or(d.max_k);
    if (r.contains("snap_to_1")) d.snap = Number(r["snap_to_1"]).value_or(0.0);
    if (d.base <= 0.0 || d.min_k > d.max_k) {
        error = "bad ratio";
        return std::nullopt;
    }
    if (r.contains("presets") && r["presets"].is_object()) {
        static const std::map<std::string, u32> modes{
            {"16:9", static_cast<u32>(Settings::AspectRatio::R16_9)},
            {"4:3", static_cast<u32>(Settings::AspectRatio::R4_3)},
            {"21:9", static_cast<u32>(Settings::AspectRatio::R21_9)},
            {"16:10", static_cast<u32>(Settings::AspectRatio::R16_10)},
            {"stretch", static_cast<u32>(Settings::AspectRatio::Stretch)}};
        for (const auto& [key, val] : r["presets"].items()) {
            const auto mode = modes.find(Lower(key));
            const auto k = Number(val);
            if (mode == modes.end() || !k) {
                error = "bad preset " + key;
                return std::nullopt;
            }
            d.presets[mode->second] = *k;
        }
    }

    const json m = j.value("memory", json::object());
    if (!m.empty()) {
        d.search_from = m.value("search_from", std::string{"code_start"});
        if (m.contains("page_offset")) d.page_offset = Address(m["page_offset"]);
        if (m.contains("offset")) d.offset = Address(m["offset"]);
        if (m.contains("signature")) {
            const auto sig = m["signature"].is_string()
                                 ? Signature(m["signature"].get<std::string>())
                                 : std::nullopt;
            if (!sig) {
                error = "bad signature";
                return std::nullopt;
            }
            d.signature = *sig;
        }
        if (m.contains("pointer_chain")) {
            for (const auto& p : m["pointer_chain"]) {
                const auto v = Address(p);
                if (!v) {
                    error = "bad pointer_chain";
                    return std::nullopt;
                }
                d.pointer_chain.push_back(*v);
            }
        }
        if (m.contains("max_scan_mb")) {
            d.max_scan = static_cast<u64>(Number(m["max_scan_mb"]).value_or(1024.0)) << 20;
        }
        if (m.contains("settle_seconds")) d.settle_s = Number(m["settle_seconds"]).value_or(0.0);
        if (d.page_offset.has_value() == d.offset.has_value()) {
            error = "memory needs exactly one of page_offset / offset";
            return std::nullopt;
        }
        if (d.page_offset && (d.signature.empty() || *d.page_offset >= kPageSize)) {
            error = "page_offset needs a signature and must be below 0x1000";
            return std::nullopt;
        }
        if (!ParseValues(j.value("values", json::array()), d.values, false)) {
            error = "bad values";
            return std::nullopt;
        }
    }

    if (j.contains("files")) {
        for (const auto& f : j["files"]) {
            PatchFile pf;
            pf.path = f.value("path", std::string{});
            const std::string format = Lower(f.value("format", std::string{"pchtxt"}));
            pf.ips = format == "ips";
            if (pf.path.empty() || (format != "pchtxt" && format != "ips") ||
                !ParseValues(f.value("values", json::array()), pf.values, true)) {
                error = "bad files entry";
                return std::nullopt;
            }
            if (f.contains("comment")) {
                pf.comment_starts_with = f["comment"].value("starts_with", std::string{});
                pf.comment_text = f["comment"].value("text", std::string{});
            }
            d.files.push_back(std::move(pf));
        }
    }
    d.files_before_boot = j.value("update_files_before_boot", true);
    if (d.values.empty() && d.files.empty()) {
        error = "nothing to write (no memory values and no files)";
        return std::nullopt;
    }
    return d;
}

fs::path ModRoot(u64 title_id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir) / fmt::format("{:016X}", title_id);
}

std::vector<fs::path> JsonFilesIn(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec) && Lower(e.path().extension().string()) == ".json") {
            out.push_back(e.path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<Descriptor> Load(u64 title_id) {
    std::map<std::string, fs::path> by_name; // user files replace defaults of the same name
    const fs::path exe_dir = fs::path(QCoreApplication::applicationDirPath().toStdU16String());
    for (const auto& f : JsonFilesIn(exe_dir / "aspect_sync")) {
        by_name[Lower(f.filename().string())] = f;
    }
    for (const auto& f :
         JsonFilesIn(Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "aspect_sync")) {
        by_name[Lower(f.filename().string())] = f;
    }
    std::vector<std::pair<fs::path, fs::path>> files; // (file, own mod dir)
    for (const auto& [name, f] : by_name) {
        files.emplace_back(f, fs::path{});
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(ModRoot(title_id), ec)) {
        const fs::path f = e.path() / "aspect_sync.json";
        if (e.is_directory(ec) && fs::is_regular_file(f, ec)) {
            files.emplace_back(f, e.path());
        }
    }

    std::vector<Descriptor> out;
    for (const auto& [file, mod_dir] : files) {
        std::string error;
        auto d = Parse(file, error);
        if (!d) {
            LOG_WARNING(Frontend, "ModAspectSync: skipped {}: {}", file.string(), error);
            continue;
        }
        if (std::find(d->title_ids.begin(), d->title_ids.end(), title_id) == d->title_ids.end()) {
            continue;
        }
        d->own_mod_dir = mod_dir;
        if (!mod_dir.empty() && d->mods.empty()) {
            d->mods.push_back(mod_dir.filename().string());
        }
        out.push_back(std::move(*d));
    }
    return out;
}

// Mod folders of this title whose names match the descriptor (all of them if it names none).
std::vector<fs::path> MatchingModDirs(const Descriptor& d, u64 title_id, bool enabled_only) {
    std::vector<fs::path> out;
    const std::vector<std::string>* disabled = nullptr;
    if (const auto it = Settings::values.disabled_addons.find(title_id);
        it != Settings::values.disabled_addons.end()) {
        disabled = &it->second;
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(ModRoot(title_id), ec)) {
        if (!e.is_directory(ec)) {
            continue;
        }
        const std::string name = e.path().filename().string();
        const bool listed =
            d.mods.empty() || std::any_of(d.mods.begin(), d.mods.end(),
                                          [&](const std::string& p) { return Glob(p, name); });
        if (!listed) {
            continue;
        }
        if (enabled_only && disabled &&
            std::find(disabled->begin(), disabled->end(), name) != disabled->end()) {
            continue;
        }
        out.push_back(e.path());
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Ratio

// 0 = 16:9, 1 = 4:3, 2 = 21:9, 3 = 16:10, 4 = Stretch to Window (the render area).
double ModeAspect(double window_aspect) {
    switch (Settings::values.aspect_ratio.GetValue()) {
    case Settings::AspectRatio::R4_3:
        return 4.0 / 3.0;
    case Settings::AspectRatio::R21_9:
        return 21.0 / 9.0;
    case Settings::AspectRatio::R16_10:
        return 16.0 / 10.0;
    case Settings::AspectRatio::Stretch:
        return window_aspect;
    default:
        return 16.0 / 9.0;
    }
}

// k as the game will see it (rounded to float, like the values written).
double RatioFor(const Descriptor& d, double aspect) {
    const auto mode = static_cast<u32>(Settings::values.aspect_ratio.GetValue());
    double k;
    if (const auto it = d.presets.find(mode); it != d.presets.end()) {
        k = it->second;
    } else {
        k = std::clamp(aspect / d.base, d.min_k, d.max_k);
        if (std::abs(k - 1.0) < d.snap) {
            k = 1.0;
        }
    }
    return static_cast<double>(static_cast<float>(k));
}

// ---------------------------------------------------------------------------------------------
// Mod files

std::string HexBytes(const std::vector<u8>& b) {
    std::string s;
    for (u8 x : b) {
        s += fmt::format("{:02X}", x);
    }
    return s;
}

std::string FillText(std::string text, double k, double aspect) {
    for (const auto& [key, v] : {std::pair{"{k}", k}, std::pair{"{aspect}", aspect}}) {
        for (size_t p; (p = text.find(key)) != std::string::npos;) {
            text.replace(p, std::strlen(key), fmt::format("{:.5f}", v));
        }
    }
    return text;
}

bool StartsWithNoCase(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), s.begin(), [](char a, char b) {
               return std::toupper(static_cast<unsigned char>(a)) ==
                      std::toupper(static_cast<unsigned char>(b));
           });
}

// Rewrites the listed "ADDR VALUE" lines and the comment line; keeps everything else (and the
// line endings) as it is.
std::string UpdatePchtxt(const std::string& old_text, const PatchFile& pf, double k, double aspect) {
    std::vector<std::pair<std::string, std::string>> lines;
    for (const auto& v : pf.values) {
        const auto val = Expr(v.expr, k, aspect).Eval();
        if (val) {
            lines.emplace_back(fmt::format("{:08X}", v.at), HexBytes(Encode(v.type, *val)));
        }
    }
    std::string out;
    out.reserve(old_text.size() + 64);
    size_t pos = 0;
    while (pos < old_text.size()) {
        size_t end = old_text.find('\n', pos);
        const bool has_nl = end != std::string::npos;
        if (!has_nl) {
            end = old_text.size();
        }
        std::string line = old_text.substr(pos, end - pos);
        const bool has_cr = !line.empty() && line.back() == '\r';
        if (has_cr) {
            line.pop_back();
        }
        for (const auto& [addr, value] : lines) {
            if (StartsWithNoCase(line, addr + " ")) {
                line = addr + " " + value;
            }
        }
        if (!pf.comment_starts_with.empty() && line.starts_with(pf.comment_starts_with)) {
            line = FillText(pf.comment_text, k, aspect);
        }
        out += line;
        if (has_cr) {
            out += '\r';
        }
        if (has_nl) {
            out += '\n';
        }
        pos = end + 1;
    }
    return out;
}

// Overwrites bytes inside existing IPS / IPS32 records (records are not added or resized).
std::string UpdateIps(std::string data, const PatchFile& pf, double k, double aspect) {
    const bool ips32 = data.starts_with("IPS32");
    if (!ips32 && !data.starts_with("PATCH")) {
        return data;
    }
    const size_t off_len = ips32 ? 4 : 3;
    struct Rec {
        u64 offset, size, data_pos;
    };
    std::vector<Rec> recs;
    size_t p = ips32 ? 5 : 5;
    const auto be = [&](size_t at, size_t n) {
        u64 v = 0;
        for (size_t i = 0; i < n; ++i) {
            v = (v << 8) | static_cast<u8>(data[at + i]);
        }
        return v;
    };
    while (p + off_len <= data.size()) {
        if ((ips32 && data.compare(p, 4, "EEOF") == 0) || (!ips32 && data.compare(p, 3, "EOF") == 0)) {
            break;
        }
        if (p + off_len + 2 > data.size()) {
            break;
        }
        const u64 offset = be(p, off_len);
        const u64 size = be(p + off_len, 2);
        p += off_len + 2;
        if (size == 0) { // RLE record: not editable
            p += 3;
            continue;
        }
        if (p + size > data.size()) {
            break;
        }
        recs.push_back({offset, size, p});
        p += size;
    }
    for (const auto& v : pf.values) {
        const auto val = Expr(v.expr, k, aspect).Eval();
        if (!val) {
            continue;
        }
        const auto bytes = Encode(v.type, *val);
        for (const auto& r : recs) {
            if (v.at >= r.offset && v.at + bytes.size() <= r.offset + r.size) {
                std::memcpy(data.data() + r.data_pos + (v.at - r.offset), bytes.data(), bytes.size());
            }
        }
    }
    return data;
}

void UpdateFiles(const Descriptor& d, u64 title_id, double k, double aspect) {
    std::vector<fs::path> dirs = d.own_mod_dir.empty() ? MatchingModDirs(d, title_id, false)
                                                       : std::vector<fs::path>{d.own_mod_dir};
    for (const auto& dir : dirs) {
        for (const auto& pf : d.files) {
            const fs::path path = dir / fs::path(pf.path);
            std::error_code ec;
            if (!fs::is_regular_file(path, ec)) {
                continue;
            }
            std::string old_text;
            {
                std::ifstream in(path, std::ios::binary);
                if (!in) {
                    continue;
                }
                old_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            const std::string new_text = pf.ips ? UpdateIps(old_text, pf, k, aspect)
                                                : UpdatePchtxt(old_text, pf, k, aspect);
            if (new_text == old_text) {
                continue;
            }
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out || !out.write(new_text.data(), static_cast<std::streamsize>(new_text.size()))) {
                LOG_WARNING(Frontend, "ModAspectSync: could not write {}", path.string());
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Guest memory

bool Matches(Core::Memory::Memory& memory, u64 addr, const std::vector<std::optional<u8>>& sig) {
    if (sig.empty()) {
        return memory.GetPointerSilent(addr) != nullptr;
    }
    const u8* p = memory.GetPointerSilent(addr);
    if (p == nullptr) {
        return false;
    }
    // a signature never crosses into an unmapped page unchecked
    if (((addr & (kPageSize - 1)) + sig.size() > kPageSize) &&
        memory.GetPointerSilent((addr + sig.size() - 1) & ~(kPageSize - 1)) == nullptr) {
        return false;
    }
    for (size_t i = 0; i < sig.size(); ++i) {
        if (sig[i] && memory.Read8(addr + i) != *sig[i]) {
            return false;
        }
    }
    return true;
}

std::optional<u64> SearchBase(Kernel::KProcess* process, const std::string& from) {
    const std::string f = Lower(from);
    if (f.empty() || f == "code_start") {
        return GetInteger(process->GetEntryPoint());
    }
    if (f == "main") {
        return GetInteger(Core::FindMainModuleEntrypoint(process));
    }
    for (const auto& [base, name] : Core::FindModules(process)) {
        const std::string n = Lower(name);
        if (n == f || fs::path(n).stem().string() == f) {
            return base;
        }
    }
    return std::nullopt;
}

u64 Locate(Kernel::KProcess* process, const Descriptor& d) {
    auto& memory = process->GetMemory();
    const auto base = SearchBase(process, d.search_from);
    if (!base) {
        return 0;
    }
    if (d.offset) {
        const u64 addr = *base + *d.offset;
        return Matches(memory, addr, d.signature) ? addr : 0;
    }
    u64 unmapped = 0;
    for (u64 page = *base & ~(kPageSize - 1); page < *base + d.max_scan; page += kPageSize) {
        if (memory.GetPointerSilent(page) == nullptr) {
            if (++unmapped > kMaxUnmappedRun) {
                break;
            }
            continue;
        }
        unmapped = 0;
        if (Matches(memory, page + *d.page_offset, d.signature)) {
            return page + *d.page_offset;
        }
    }
    return 0;
}

// Follows the pointer chain from the found block: [[block + c0] + c1] ... + cN.
std::optional<u64> Target(Core::Memory::Memory& memory, const Descriptor& d) {
    u64 addr = d.block;
    for (size_t i = 0; i < d.pointer_chain.size(); ++i) {
        addr += d.pointer_chain[i];
        if (i + 1 < d.pointer_chain.size()) {
            if (memory.GetPointerSilent(addr) == nullptr) {
                return std::nullopt;
            }
            addr = memory.Read64(addr);
        }
    }
    return addr;
}

// ---------------------------------------------------------------------------------------------
// State

struct State {
    const Kernel::KProcess* process{};
    u64 title_id{};
    bool loaded{};
    std::vector<Descriptor> descriptors;
};
State state;

void LoadFor(u64 title_id) {
    state.descriptors = Load(title_id);
    state.title_id = title_id;
    state.loaded = true;
    for (const auto& d : state.descriptors) {
        const auto enabled = MatchingModDirs(d, title_id, true);
        LOG_INFO(Frontend, "ModAspectSync: descriptor '{}' ({}) matches {:016X}, {} enabled mod(s){}",
                 d.name, d.source.string(), title_id, enabled.size(),
                 d.mods.empty() ? " (any mod)" : "");
    }
    if (state.descriptors.empty()) {
        LOG_INFO(Frontend, "ModAspectSync: no descriptor for {:016X}", title_id);
    }
}

bool Active(const Descriptor& d, u64 title_id) {
    return d.mods.empty() || !MatchingModDirs(d, title_id, true).empty();
}

void Tick(Core::System& system, const GRenderWindow* render_window) {
    if (!Settings::values.mod_aspect_sync.GetValue()) {
        state = {};
        return;
    }
    if (!system.IsPoweredOn() || system.IsShuttingDown()) {
        state.process = nullptr; // descriptors loaded by BeforeBoot stay for the coming boot
        return;
    }
    Kernel::KProcess* process = system.ApplicationProcess();
    if (process == nullptr) {
        return;
    }
    const u64 title_id = system.GetApplicationProcessProgramID();
    if (!state.loaded || title_id != state.title_id) {
        LoadFor(title_id);
    }
    if (process != state.process) {
        state.process = process;
        for (auto& d : state.descriptors) {
            d.block = 0;
            d.next_scan = {};
        }
    }
    if (state.descriptors.empty()) {
        return;
    }

    // Render area (the old helpers measured the largest child window, i.e. this render widget).
    const auto& layout = render_window->GetFramebufferLayout();
    double window_aspect = 0.0;
    if (layout.width >= 200 && layout.height >= 200) {
        window_aspect = double(layout.width) / double(layout.height);
    }
    const auto mode = static_cast<u32>(Settings::values.aspect_ratio.GetValue());
    const double aspect = ModeAspect(window_aspect);
    if (aspect <= 0.0) {
        return;
    }
    auto& memory = process->GetMemory();
    const auto now = Clock::now();

    for (auto& d : state.descriptors) {
        const double k = RatioFor(d, aspect);
        if (!d.files.empty() && std::abs(k - d.last_file_k) > 0.002) {
            UpdateFiles(d, title_id, k, aspect);
            d.last_file_k = k;
            LOG_INFO(Frontend, "ModAspectSync: [{}] mod file set to ratio {:.4f} (aspect {:.4f}, mode {})",
                     d.name, k, aspect, mode);
        }
        if (d.values.empty()) {
            continue;
        }
        if (d.block == 0 || !Matches(memory, d.block, d.signature)) {
            if (d.block != 0) {
                LOG_INFO(Frontend, "ModAspectSync: [{}] mod block gone, looking for it again", d.name);
                d.block = 0;
            }
            if (now < d.next_scan) {
                continue;
            }
            d.next_scan = now + kScanInterval;
            if (!Active(d, title_id)) {
                continue;
            }
            d.block = Locate(process, d);
            if (d.block == 0) {
                continue; // mod not enabled (or not loaded yet)
            }
            d.found_at = now;
            LOG_INFO(Frontend, "ModAspectSync: [{}] found the mod block at guest 0x{:X}", d.name,
                     d.block);
        }
        if (now - d.found_at < std::chrono::duration<double>(d.settle_s)) {
            continue;
        }
        const auto target = Target(memory, d);
        if (!target) {
            continue;
        }
        bool wrote = false;
        for (const auto& v : d.values) {
            const auto val = Expr(v.expr, k, aspect).Eval();
            if (!val) {
                continue;
            }
            const auto bytes = Encode(v.type, *val);
            const u64 addr = *target + v.at;
            u8* const p = memory.GetPointerSilent(addr);
            if (p == nullptr ||
                memory.GetPointerSilent((addr + bytes.size() - 1) & ~(kPageSize - 1)) == nullptr) {
                continue;
            }
            if (((addr & (kPageSize - 1)) + bytes.size()) <= kPageSize) {
                if (std::memcmp(p, bytes.data(), bytes.size()) != 0) {
                    std::memcpy(p, bytes.data(), bytes.size());
                    wrote = true;
                }
            } else {
                for (size_t i = 0; i < bytes.size(); ++i) {
                    if (memory.Read8(addr + i) != bytes[i]) {
                        memory.Write8(addr + i, bytes[i]);
                        wrote = true;
                    }
                }
            }
        }
        if (wrote) {
            LOG_INFO(Frontend, "ModAspectSync: [{}] applied ratio {:.4f} (aspect {:.4f}, mode {})",
                     d.name, k, aspect, mode);
        }
    }
}

// The filter runs before resizeEvent updates the framebuffer layout.
// Queue one refresh for the last geometry delivered in this event cycle.
class DreadResize final : public QTimer {
public:
    DreadResize(GRenderWindow* window, Core::System& system) : QTimer(window) {
        setSingleShot(true);
        QObject::connect(this, &QTimer::timeout, this, [window, &system] {
            if (state.title_id == 0x010093801237C000ULL && system.IsPoweredOn() &&
                !system.IsShuttingDown() && system.ApplicationProcess() &&
                system.GetApplicationProcessProgramID() == state.title_id) {
                Tick(system, window);
            }
        });
        window->installEventFilter(this);
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        if (event->type() == QEvent::Resize && state.title_id == 0x010093801237C000ULL &&
            !isActive()) {
            start(0);
        }
        return QTimer::eventFilter(object, event);
    }
};

} // namespace

void Install(QWidget* parent, GRenderWindow* render_window, Core::System& system) {
    new DreadResize(render_window, system);
    auto* timer = new QTimer(parent);
    timer->setInterval(kTickMs);
    QObject::connect(timer, &QTimer::timeout, render_window,
                     [&system, render_window] { Tick(system, render_window); });
    timer->start();
}

void BeforeBoot(u64 title_id, QWidget* window) {
    if (!Settings::values.mod_aspect_sync.GetValue()) {
        return;
    }
    state = {};
    LoadFor(title_id);
    // Game not booted yet: with Stretch, assume it will fill the display Eden is on (as the old
    // helper did); the running game is corrected on the first tick anyway.
    double screen_aspect = 0.0;
    if (const QScreen* screen = window ? window->screen() : nullptr) {
        const QRect g = screen->geometry();
        if (g.height() > 0) {
            screen_aspect = double(g.width()) / double(g.height());
        }
    }
    const double aspect = ModeAspect(screen_aspect);
    if (aspect <= 0.0) {
        return;
    }
    for (auto& d : state.descriptors) {
        if (d.files.empty() || !d.files_before_boot) {
            continue;
        }
        const double k = RatioFor(d, aspect);
        UpdateFiles(d, title_id, k, aspect);
        LOG_INFO(Frontend, "ModAspectSync: [{}] mod file set to ratio {:.4f} before boot (aspect {:.4f})",
                 d.name, k, aspect);
    }
}

} // namespace ModAspectSync
