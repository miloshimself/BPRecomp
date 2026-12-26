#include "vfs.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <unistd.h>

namespace bp::win32 {

namespace fs = std::filesystem;

namespace {
std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
bool write_file_atomic(const std::string& host_path, const std::string& content) {
    std::string tmp = host_path + ".tmp." + std::to_string(static_cast<unsigned long long>(::getpid()));
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out.good()) { std::remove(tmp.c_str()); return false; }
    }
    if (std::rename(tmp.c_str(), host_path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}
}  // namespace

VFS& VFS::instance() {
    static VFS inst;
    return inst;
}

void VFS::init(const std::string& game_root, const std::string& save_root) {
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(game_root, ec);
    game_root_ = ec ? game_root : canon.string();
    save_root_ = save_root;
    fs::create_directories(save_root_ + "/Save", ec);
    fs::create_directories(save_root_ + "/Criterion Games/Burnout Paradise/Save", ec);

    // Auto-invalidate outdated persistent ShaderCache blobs when transpiler format version changes
    static constexpr const char* kShaderCacheVersion = "BPH8";
    fs::path marker = fs::path(save_root_) / ".shader_cache_version";
    std::string cur_ver;
    {
        std::ifstream mf(marker);
        if (mf) std::getline(mf, cur_ver);
    }
    if (cur_ver != kShaderCacheVersion) {
        const char* subdirs[] = {
            "Criterion Games/Burnout Paradise/ShaderCache",
            "Criterion Games/Burnout Paradise",
            "ShaderCache"
        };
        for (const char* sub : subdirs) {
            fs::path dir = fs::path(save_root_) / sub;
            if (!fs::is_directory(dir, ec)) continue;
            for (const auto& ent : fs::directory_iterator(dir, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                std::string fn = to_lower(ent.path().filename().string());
                if (std::string(sub).find("ShaderCache") != std::string::npos || fn.find("shadercache") != std::string::npos) {
                    fs::remove(ent.path(), ec);
                }
            }
        }
        // Also remove stale Metal binary pipeline archives when shader transpiler format changes
        if (fs::is_directory(save_root_, ec)) {
            for (const auto& ent : fs::directory_iterator(save_root_, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                std::string fn = ent.path().filename().string();
                if (fn.rfind("MetalPipelineCache_", 0) == 0) {
                    fs::remove(ent.path(), ec);
                }
            }
        }
        std::ofstream omf(marker, std::ios::trunc);
        if (omf) omf << kShaderCacheVersion << "\n";
    }
}

std::string VFS::resolve_case_insensitive(const std::string& base_dir, const std::string& rel_path, bool for_write) const {
    const bool is_read_game = (!for_write && base_dir == game_root_);
    std::string cache_key;
    if (is_read_game) {
        cache_key = to_lower(rel_path);
        std::lock_guard<std::mutex> lk(cache_mtx_);
        auto it = path_cache_.find(cache_key);
        if (it != path_cache_.end()) return it->second;
    }

    // Fast path: 1 syscall check when direct relative path exists (handles case-insensitive APFS & exact matches)
    if (rel_path.find("..") == std::string::npos) {
        std::string direct_full = base_dir + "/" + rel_path;
        if (::access(direct_full.c_str(), F_OK) == 0) {
            if (is_read_game) {
                std::lock_guard<std::mutex> lk(cache_mtx_);
                path_cache_[cache_key] = direct_full;
            }
            return direct_full;
        }
    }

    fs::path base_p(base_dir);
    fs::path cur(base_dir);
    std::stringstream ss(rel_path);
    std::string part;
    bool all_matched = true;
    while (std::getline(ss, part, '/')) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (cur != base_p && cur.string().size() > base_dir.size()) {
                cur = cur.parent_path();
            }
            continue;
        }
        fs::path direct = cur / part;
        if (::access(direct.c_str(), F_OK) == 0) {
            cur = direct;
            continue;
        }
        // Case-insensitive directory lookup (scan outside cache_mtx_ so concurrent threads don't stall!)
        bool matched = false;
        std::string target_l = to_lower(part);
        if (is_read_game) {
            std::string dir_s = cur.string();
            bool have_dir = false;
            {
                std::lock_guard<std::mutex> lk(cache_mtx_);
                auto dit = dir_cache_.find(dir_s);
                if (dit != dir_cache_.end()) {
                    have_dir = true;
                    auto fit = dit->second.find(target_l);
                    if (fit != dit->second.end()) { cur = fit->second; matched = true; }
                }
            }
            if (!have_dir) {
                std::unordered_map<std::string, std::string> entries;
                std::error_code ec;
                if (fs::is_directory(cur, ec)) {
                    for (const auto& ent : fs::directory_iterator(cur, ec)) {
                        std::string fn = ent.path().filename().string();
                        entries[to_lower(fn)] = ent.path().string();
                    }
                }
                auto fit = entries.find(target_l);
                if (fit != entries.end()) { cur = fit->second; matched = true; }
                std::lock_guard<std::mutex> lk(cache_mtx_);
                dir_cache_.emplace(dir_s, std::move(entries));
            }
        } else {
            std::error_code ec;
            if (fs::is_directory(cur, ec)) {
                for (const auto& ent : fs::directory_iterator(cur, ec)) {
                    if (to_lower(ent.path().filename().string()) == target_l) {
                        cur = ent.path();
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (!matched) {
            all_matched = false;
            cur = direct;
        }
    }
    std::string res = cur.string();
    if (is_read_game && all_matched) {
        std::lock_guard<std::mutex> lk(cache_mtx_);
        path_cache_[cache_key] = res;
    }
    return res;
}

std::string VFS::resolve_path(const std::string& win_path, bool for_write) const {
    if (win_path.empty()) return game_root_;

    // Normalize backslashes to forward slashes
    std::string p = win_path;
    std::replace(p.begin(), p.end(), '\\', '/');

    // Strip leading \\?\ if present
    if (p.rfind("//?/", 0) == 0) p = p.substr(4);

    // Already an absolute macOS path inside save_root_ or game_root_: resolve suffix case-insensitively (for case-sensitive APFS!)
    if (!save_root_.empty() && p.rfind(save_root_, 0) == 0) {
        std::string tail = p.substr(save_root_.size());
        while (!tail.empty() && tail[0] == '/') tail.erase(tail.begin());
        return tail.empty() ? save_root_ : resolve_case_insensitive(save_root_, tail, for_write);
    }
    if (!game_root_.empty() && p.rfind(game_root_, 0) == 0) {
        std::string tail = p.substr(game_root_.size());
        while (!tail.empty() && tail[0] == '/') tail.erase(tail.begin());
        return tail.empty() ? game_root_ : resolve_case_insensitive(game_root_, tail, for_write);
    }
    if (p.rfind("/Users/", 0) == 0 || p.rfind("/tmp/", 0) == 0) {
        return p;
    }

    std::string pl = to_lower(p);

    // Redirect Criterion Games / Burnout Paradise AppData/Save paths to save_root_
    auto crit_pos = pl.find("criterion games");
    if (crit_pos != std::string::npos) {
        std::string tail = p.substr(crit_pos);
        return resolve_case_insensitive(save_root_, tail, for_write);
    }

    // Handle Windows drive letter paths (e.g. C:/BurnoutParadise/...)
    if (p.size() >= 2 && p[1] == ':' && std::isalpha(static_cast<unsigned char>(p[0]))) {
        std::string tail = p.substr(2);
        while (!tail.empty() && tail[0] == '/') tail.erase(tail.begin());
        if (to_lower(tail).rfind("burnoutparadise/", 0) == 0) {
            tail = tail.substr(16);
        } else if (to_lower(tail).rfind("burnoutparadise", 0) == 0 && tail.size() == 15) {
            return game_root_;
        }
        return resolve_case_insensitive(game_root_, tail, for_write);
    }

    // Relative path -> resolve inside game_root_
    while (!p.empty() && p[0] == '/') p.erase(p.begin());
    return resolve_case_insensitive(game_root_, p, for_write);
}

void VFS::ensure_default_config(uint32_t width, uint32_t height) {
    std::string cfg_dir = save_root_ + "/Criterion Games/Burnout Paradise";
    std::error_code ec;
    fs::create_directories(cfg_dir, ec);
    std::string cfg_path = cfg_dir + "/Config.ini";
    if (fs::exists(cfg_path, ec)) return;

    std::ofstream f(cfg_path);
    if (!f) return;
    f << "[Config]\n"
      << "AdapterIndex=0\n"
      << "Width=" << width << "\n"
      << "Height=" << height << "\n"
      << "NumMonitors=1\n"
      << "CarMonitor=0\n"
      << "HUDFullWidth=0\n"
      << "AntiAliasing=0\n"
      << "OverallQuality=3\n"
      << "SpeakerSetup=2\n"
      << "Webcam=0\n"
      << "VoipInput=-1\n"
      << "VoipOutput=-1\n";
}

std::string VFS::ini_get_string(const std::string& file, const std::string& section,
                                const std::string& key, const std::string& def_val) const {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::string host = resolve_path(file, false);
    std::ifstream f(host);
    if (!f) return def_val;

    std::string sec_l = to_lower(section);
    std::string key_l = to_lower(key);
    std::string cur_sec;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
            cur_sec = to_lower(trim(t.substr(1, t.size() - 2)));
            continue;
        }
        if (cur_sec == sec_l) {
            auto eq = t.find('=');
            if (eq != std::string::npos) {
                if (to_lower(trim(t.substr(0, eq))) == key_l) {
                    return trim(t.substr(eq + 1));
                }
            }
        }
    }
    return def_val;
}

int32_t VFS::ini_get_int(const std::string& file, const std::string& section,
                         const std::string& key, int32_t def_val) const {
    std::string s = ini_get_string(file, section, key, "");
    if (s.empty()) return def_val;
    return static_cast<int32_t>(std::strtol(s.c_str(), nullptr, 0));
}

bool VFS::ini_write_string(const std::string& file, const std::string& section,
                           const std::string& key, const std::string& val) {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::string host = resolve_path(file, true);
    std::error_code ec;
    fs::create_directories(fs::path(host).parent_path(), ec);

    // Load existing INI sections preserving order
    std::vector<std::string> sec_order;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> data;
    std::map<std::string, std::string> sec_orig;

    {
        std::ifstream f(host);
        std::string cur_sec;
        std::string line;
        while (std::getline(f, line)) {
            std::string t = trim(line);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;
            if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
                std::string orig = trim(t.substr(1, t.size() - 2));
                cur_sec = to_lower(orig);
                if (!sec_orig.count(cur_sec)) {
                    sec_orig[cur_sec] = orig;
                    sec_order.push_back(cur_sec);
                }
                continue;
            }
            auto eq = t.find('=');
            if (eq != std::string::npos && !cur_sec.empty()) {
                data[cur_sec].emplace_back(trim(t.substr(0, eq)), trim(t.substr(eq + 1)));
            }
        }
    }

    std::string sec_l = to_lower(section);
    std::string key_l = to_lower(key);
    if (!sec_orig.count(sec_l)) {
        sec_orig[sec_l] = section;
        sec_order.push_back(sec_l);
    }
    bool updated = false;
    for (auto& kv : data[sec_l]) {
        if (to_lower(kv.first) == key_l) {
            kv.second = val;
            updated = true;
            break;
        }
    }
    if (!updated) data[sec_l].emplace_back(key, val);

    std::ostringstream out;
    for (const auto& sl : sec_order) {
        out << "[" << sec_orig[sl] << "]\n";
        for (const auto& kv : data[sl]) {
            out << kv.first << "=" << kv.second << "\n";
        }
        out << "\n";
    }
    return write_file_atomic(host, out.str());
}

bool VFS::ini_delete_key(const std::string& file, const std::string& section, const std::string& key) {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::string host = resolve_path(file, true);
    std::vector<std::string> sec_order;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> data;
    std::map<std::string, std::string> sec_orig;
    {
        std::ifstream f(host);
        if (!f) return true;
        std::string cur_sec, line;
        while (std::getline(f, line)) {
            std::string t = trim(line);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;
            if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
                std::string orig = trim(t.substr(1, t.size() - 2));
                cur_sec = to_lower(orig);
                if (!sec_orig.count(cur_sec)) { sec_orig[cur_sec] = orig; sec_order.push_back(cur_sec); }
                continue;
            }
            auto eq = t.find('=');
            if (eq != std::string::npos && !cur_sec.empty())
                data[cur_sec].emplace_back(trim(t.substr(0, eq)), trim(t.substr(eq + 1)));
        }
    }
    std::string sec_l = to_lower(section), key_l = to_lower(key);
    auto it = data.find(sec_l);
    if (it != data.end()) {
        auto& v = it->second;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& kv) { return to_lower(kv.first) == key_l; }), v.end());
    }
    std::ostringstream out;
    for (const auto& sl : sec_order) {
        out << "[" << sec_orig[sl] << "]\n";
        for (const auto& kv : data[sl]) out << kv.first << "=" << kv.second << "\n";
        out << "\n";
    }
    return write_file_atomic(host, out.str());
}

bool VFS::ini_delete_section(const std::string& file, const std::string& section) {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::string host = resolve_path(file, true);
    std::vector<std::string> sec_order;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> data;
    std::map<std::string, std::string> sec_orig;
    {
        std::ifstream f(host);
        if (!f) return true;
        std::string cur_sec, line;
        while (std::getline(f, line)) {
            std::string t = trim(line);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;
            if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
                std::string orig = trim(t.substr(1, t.size() - 2));
                cur_sec = to_lower(orig);
                if (!sec_orig.count(cur_sec)) { sec_orig[cur_sec] = orig; sec_order.push_back(cur_sec); }
                continue;
            }
            auto eq = t.find('=');
            if (eq != std::string::npos && !cur_sec.empty())
                data[cur_sec].emplace_back(trim(t.substr(0, eq)), trim(t.substr(eq + 1)));
        }
    }
    std::string sec_l = to_lower(section);
    sec_order.erase(std::remove(sec_order.begin(), sec_order.end(), sec_l), sec_order.end());
    std::ostringstream out;
    for (const auto& sl : sec_order) {
        out << "[" << sec_orig[sl] << "]\n";
        for (const auto& kv : data[sl]) out << kv.first << "=" << kv.second << "\n";
        out << "\n";
    }
    return write_file_atomic(host, out.str());
}

std::vector<std::string> VFS::ini_get_section_names(const std::string& file) const {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::vector<std::string> names;
    std::string host = resolve_path(file, false);
    std::ifstream f(host);
    if (!f) return names;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
            std::string sec = trim(t.substr(1, t.size() - 2));
            if (!sec.empty()) names.push_back(sec);
        }
    }
    return names;
}

std::vector<std::string> VFS::ini_get_section(const std::string& file, const std::string& section) const {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::vector<std::string> entries;
    std::string host = resolve_path(file, false);
    std::ifstream f(host);
    if (!f) return entries;
    std::string sec_l = to_lower(section);
    std::string cur_sec;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
            cur_sec = to_lower(trim(t.substr(1, t.size() - 2)));
            continue;
        }
        if (cur_sec == sec_l) {
            auto eq = t.find('=');
            if (eq != std::string::npos) {
                std::string k = trim(t.substr(0, eq));
                std::string v = trim(t.substr(eq + 1));
                entries.push_back(k + "=" + v);
            }
        }
    }
    return entries;
}

bool VFS::ini_write_section(const std::string& file, const std::string& section,
                            const std::vector<std::string>& entries) {
    std::lock_guard<std::mutex> lk(ini_mtx_);
    std::string host = resolve_path(file, true);
    std::error_code ec;
    fs::create_directories(fs::path(host).parent_path(), ec);

    std::vector<std::string> sec_order;
    std::map<std::string, std::vector<std::string>> data;
    std::map<std::string, std::string> sec_orig;
    {
        std::ifstream f(host);
        std::string cur_sec, line;
        while (std::getline(f, line)) {
            std::string t = trim(line);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;
            if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
                std::string orig = trim(t.substr(1, t.size() - 2));
                cur_sec = to_lower(orig);
                if (!sec_orig.count(cur_sec)) { sec_orig[cur_sec] = orig; sec_order.push_back(cur_sec); }
                continue;
            }
            if (!cur_sec.empty() && t.find('=') != std::string::npos) {
                data[cur_sec].push_back(t);
            }
        }
    }

    std::string sec_l = to_lower(section);
    if (!sec_orig.count(sec_l)) {
        sec_orig[sec_l] = section;
        sec_order.push_back(sec_l);
    }
    data[sec_l] = entries;

    std::ostringstream out;
    for (const auto& sl : sec_order) {
        out << "[" << sec_orig[sl] << "]\n";
        for (const auto& entry : data[sl]) out << entry << "\n";
        out << "\n";
    }
    return write_file_atomic(host, out.str());
}

}  // namespace bp::win32
