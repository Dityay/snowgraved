#include "sysfs.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

namespace snowgraved::sysfs {

namespace {

constexpr auto kRawCacheTtl = std::chrono::milliseconds(800);

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string join_path(const std::string& root, const std::string& rel) {
    if (root.empty() || root == "/") return "/" + rel;
    if (root.back() == '/') return root + rel;
    return root + "/" + rel;
}

std::optional<std::string> find_thermal_entry(const std::string& root,
                                              const std::string& prefix,
                                              const std::string& target_type,
                                              const std::string& leaf) {
    std::string base = join_path(root, "sys/class/thermal");
    DIR* dir = ::opendir(base.c_str());
    if (!dir) return std::nullopt;
    struct dirent* ent;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strncmp(ent->d_name, prefix.c_str(), prefix.size()) != 0) continue;
        std::string entry_dir = base + "/" + ent->d_name;
        auto type_str = read_text_file(entry_dir + "/type");
        if (type_str && trim(*type_str) == target_type) {
            ::closedir(dir);
            return entry_dir + "/" + leaf;
        }
    }
    ::closedir(dir);
    return std::nullopt;
}

}  // namespace

std::optional<int64_t> RawCache::get(const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(path);
    if (it == entries_.end()) return std::nullopt;
    if (std::chrono::steady_clock::now() - it->second.at >= kRawCacheTtl) {
        return std::nullopt;
    }
    return it->second.value;
}

void RawCache::put(const std::string& path, int64_t value) {
    std::lock_guard<std::mutex> lock(mu_);
    entries_[path] = Entry{value, std::chrono::steady_clock::now()};
}

void RawCache::invalidate(const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.erase(path);
}

void RawCache::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
}

SysfsNode::~SysfsNode() {
    if (fd_ >= 0) ::close(fd_);
}

SysfsNode::SysfsNode(SysfsNode&& other) noexcept
    : fd_(other.fd_), path_(std::move(other.path_)) {
    other.fd_ = -1;
}

SysfsNode& SysfsNode::operator=(SysfsNode&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = other.fd_;
        path_ = std::move(other.path_);
        other.fd_ = -1;
    }
    return *this;
}

std::optional<SysfsNode> SysfsNode::open(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    return SysfsNode(fd, path);
}

std::optional<int32_t> SysfsNode::read_i32() {
    if (fd_ < 0) return std::nullopt;
    auto v = read_i64_fd(fd_);
    if (!v) return std::nullopt;
    if (*v < INT32_MIN || *v > INT32_MAX) return std::nullopt;
    return static_cast<int32_t>(*v);
}

std::optional<int32_t> SysfsNode::read_i32_cached(RawCache* cache) {
    if (cache) {
        if (auto v = cache->get(path_)) {
            if (*v >= INT32_MIN && *v <= INT32_MAX) return static_cast<int32_t>(*v);
        }
    }
    auto v = read_i32();
    if (v && cache) {
        cache->put(path_, static_cast<int64_t>(*v));
    }
    return v;
}

std::optional<int64_t> read_i64_fd(int fd) {
    if (fd < 0) return std::nullopt;
    char buf[64];
    ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return std::nullopt;
    buf[n] = '\0';
    std::string s = trim(buf);
    if (s.empty()) return std::nullopt;
    try {
        size_t pos = 0;
        long long v = std::stoll(s, &pos, 10);
        if (pos != s.size()) return std::nullopt;
        return static_cast<int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<int64_t> read_last_i64_fd(int fd) {
    if (fd < 0) return std::nullopt;
    char buf[256];
    ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return std::nullopt;
    buf[n] = '\0';
    std::istringstream iss(buf);
    std::string tok, last;
    while (iss >> tok) last = tok;
    if (last.empty()) return std::nullopt;
    try {
        size_t pos = 0;
        long long v = std::stoll(last, &pos, 10);
        if (pos != last.size()) return std::nullopt;
        return static_cast<int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<int64_t> read_i64_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    auto v = read_i64_fd(fd);
    ::close(fd);
    return v;
}

std::optional<std::string> read_text_file(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool write_text_file(const std::string& path, const std::string& content) {
    int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = ::write(fd, content.data(), content.size());
    ::close(fd);
    return n == static_cast<ssize_t>(content.size());
}

std::optional<std::string> find_zone_by_type(const std::string& zone_type, const std::string& root) {
    return find_thermal_entry(root, "thermal_zone", zone_type, "temp");
}

std::optional<std::string> find_cdev_by_type(const std::string& cdev_type, const std::string& root) {
    return find_thermal_entry(root, "cooling_device", cdev_type, "cur_state");
}

}  // namespace snowgraved::sysfs
