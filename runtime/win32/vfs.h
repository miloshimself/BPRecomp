#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bp::win32 {

class VFS {
public:
    static VFS& instance();

    void init(const std::string& game_root, const std::string& save_root);

    const std::string& game_root() const { return game_root_; }
    const std::string& save_root() const { return save_root_; }

    // Resolve a Windows path (relative or C:\...) case-insensitively to a host macOS path
    std::string resolve_path(const std::string& win_path, bool for_write = false) const;

    // Ensure a sensible default Config.ini exists in save_root if missing
    void ensure_default_config(uint32_t width = 1280, uint32_t height = 720);

    // Win32 INI helpers
    std::string ini_get_string(const std::string& file, const std::string& section,
                               const std::string& key, const std::string& def_val) const;
    int32_t ini_get_int(const std::string& file, const std::string& section,
                        const std::string& key, int32_t def_val) const;
    bool ini_write_string(const std::string& file, const std::string& section,
                          const std::string& key, const std::string& val);
    bool ini_delete_key(const std::string& file, const std::string& section,
                        const std::string& key);
    bool ini_delete_section(const std::string& file, const std::string& section);
    std::vector<std::string> ini_get_section_names(const std::string& file) const;
    std::vector<std::string> ini_get_section(const std::string& file, const std::string& section) const;
    bool ini_write_section(const std::string& file, const std::string& section,
                           const std::vector<std::string>& entries);

private:
    std::string resolve_case_insensitive(const std::string& base_dir, const std::string& rel_path, bool for_write) const;

    std::string game_root_;
    std::string save_root_;
    mutable std::mutex cache_mtx_;
    mutable std::mutex ini_mtx_;
    mutable std::unordered_map<std::string, std::string> path_cache_;
    mutable std::unordered_map<std::string, std::unordered_map<std::string, std::string>> dir_cache_;
};

}  // namespace bp::win32
