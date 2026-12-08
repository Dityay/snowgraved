#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace snowgraved::sysfs {

class RawCache {
public:
    std::optional<int64_t> get(const std::string& path);
    void put(const std::string& path, int64_t value);
    void invalidate(const std::string& path);
    void clear();

private:
    struct Entry {
        int64_t value;
        std::chrono::steady_clock::time_point at;
    };
    std::mutex mu_;
    std::unordered_map<std::string, Entry> entries_;
};

class SysfsNode {
public:
    SysfsNode() = default;
    ~SysfsNode();
    SysfsNode(const SysfsNode&) = delete;
    SysfsNode& operator=(const SysfsNode&) = delete;
    SysfsNode(SysfsNode&& other) noexcept;
    SysfsNode& operator=(SysfsNode&& other) noexcept;

    static std::optional<SysfsNode> open(const std::string& path);

    std::optional<int32_t> read_i32();
    std::optional<int32_t> read_i32_cached(RawCache* cache);
    const std::string& path() const { return path_; }

private:
    SysfsNode(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}
    int fd_ = -1;
    std::string path_;
};

std::optional<int64_t> read_i64_fd(int fd);
std::optional<int64_t> read_last_i64_fd(int fd);
std::optional<int64_t> read_i64_file(const std::string& path);
std::optional<std::string> read_text_file(const std::string& path);
bool write_text_file(const std::string& path, const std::string& content);

std::optional<std::string> find_zone_by_type(const std::string& zone_type,
                                             const std::string& root = "/");
std::optional<std::string> find_cdev_by_type(const std::string& cdev_type,
                                             const std::string& root = "/");

}  // namespace snowgraved::sysfs
