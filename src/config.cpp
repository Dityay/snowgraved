#include "config.h"

#include <cctype>
#include <fstream>
#include <sstream>

#include "crypto.h"

namespace snowgraved::config {

namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::optional<int64_t> parse_i64(const std::string& s) {
    std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    try {
        size_t pos = 0;
        long long v = std::stoll(t, &pos, 10);
        if (pos != t.size()) return std::nullopt;
        return static_cast<int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

bool is_plain_text(const std::vector<uint8_t>& bytes) {
    for (uint8_t b : bytes) {
        if (b == '\n' || b == '\r' || b == '\t') continue;
        if (b < 0x20 || b == 0x7f) return false;
    }
    return true;
}

}  // namespace

std::optional<std::string> Section::get(const std::string& key) const {
    auto it = values.find(key);
    if (it == values.end()) return std::nullopt;
    return it->second;
}

std::vector<int64_t> Section::ints(const std::string& key) const {
    std::vector<int64_t> out;
    auto val = get(key);
    if (!val) return out;
    std::istringstream iss(*val);
    std::string tok;
    while (iss >> tok) {
        if (auto n = parse_i64(tok)) {
            out.push_back(*n);
        }
    }
    return out;
}

int64_t Section::int_val(const std::string& key, int64_t def) const {
    auto val = get(key);
    if (!val) return def;
    std::istringstream iss(*val);
    std::string tok;
    if (!(iss >> tok)) return def;
    return parse_i64(tok).value_or(def);
}

std::vector<std::string> Section::words(const std::string& key) const {
    std::vector<std::string> out;
    auto val = get(key);
    if (!val) return out;
    std::istringstream iss(*val);
    std::string tok;
    while (iss >> tok) {
        out.push_back(tok);
    }
    return out;
}

std::vector<std::string> Section::plus_words(const std::string& key) const {
    std::vector<std::string> out;
    auto val = get(key);
    if (!val) return out;
    std::stringstream ss(*val);
    std::string part;
    while (std::getline(ss, part, '+')) {
        std::string t = trim(part);
        if (!t.empty()) out.push_back(t);
    }
    return out;
}

ThermalConfig parse_thermal(const std::string& text) {
    ThermalConfig cfg;
    std::optional<Section> current;

    std::istringstream iss(text);
    std::string raw;
    while (std::getline(iss, raw)) {
        std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        if (line[0] == '[') {
            auto end = line.find(']');
            if (end != std::string::npos) {
                if (current) cfg.sections.push_back(std::move(*current));
                current = Section{trim(line.substr(1, end - 1)), {}};
                continue;
            }
        }
        if (current) {
            size_t split = 0;
            while (split < line.size() && !std::isspace(static_cast<unsigned char>(line[split]))) {
                ++split;
            }
            std::string key = trim(line.substr(0, split));
            std::string value = trim(line.substr(split));
            if (!key.empty()) {
                current->values[key] = value;
            }
        }
    }
    if (current) cfg.sections.push_back(std::move(*current));
    return cfg;
}

std::vector<std::pair<int64_t, std::string>> parse_thermal_map(const std::string& text) {
    std::vector<std::pair<int64_t, std::string>> entries;
    std::istringstream iss(text);
    std::string raw;
    while (std::getline(iss, raw)) {
        std::string line = trim(raw);
        if (line.size() < 2 || line.front() != '[' || line.back() != ']') continue;
        std::string inner = line.substr(1, line.size() - 2);
        auto colon = inner.find(':');
        if (colon == std::string::npos) continue;
        auto idx = parse_i64(inner.substr(0, colon));
        if (!idx) continue;
        std::string file = trim(inner.substr(colon + 1));
        if (*idx >= 0 && *idx < 0x801 && !file.empty()) {
            entries.emplace_back(*idx, std::move(file));
        }
    }
    return entries;
}

std::vector<std::pair<std::string, std::string>> parse_region_map(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> entries;
    std::istringstream iss(text);
    std::string raw;
    while (std::getline(iss, raw)) {
        std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string version = trim(line.substr(0, colon));
        std::string file = trim(line.substr(colon + 1));
        if (!version.empty() && !file.empty()) {
            entries.emplace_back(std::move(version), std::move(file));
        }
    }
    return entries;
}

std::vector<DeviceConfig> parse_devices(const std::string& text) {
    std::vector<DeviceConfig> devices;
    std::optional<DeviceConfig> current;

    std::istringstream iss(text);
    std::string raw;
    while (std::getline(iss, raw)) {
        std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line == "[") {
            if (current && !current->name.empty()) devices.push_back(std::move(*current));
            current = DeviceConfig{};
            continue;
        }
        if (line == "]") {
            if (current && !current->name.empty()) devices.push_back(std::move(*current));
            current.reset();
            continue;
        }
        if (!current) continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = trim(line.substr(0, colon));
        std::string value = trim(line.substr(colon + 1));
        if (key == "name") {
            current->name = value;
        } else if (key == "cooling_name") {
            current->cooling_name = value;
        } else if (key == "path") {
            current->path = value;
        } else if (key == "def_target") {
            current->def_target = parse_i64(value).value_or(0);
        } else if (key == "select_higher") {
            current->select_higher = parse_i64(value).value_or(1) != 0;
        }
    }
    if (current && !current->name.empty()) devices.push_back(std::move(*current));
    return devices;
}

bool load_text(const std::string& path, std::string& out, std::string& err) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        err = path + ": open failed";
        return false;
    }
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(sz > 0 ? sz : 0));
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(raw.data()), sz)) {
        err = path + ": read failed";
        return false;
    }

    std::vector<uint8_t> plain;
    if (is_plain_text(raw)) {
        plain = std::move(raw);
    } else {
        if (!crypto::decrypt(raw, plain, err)) {
            err = path + ": " + err;
            return false;
        }
    }

    size_t end = plain.size();
    for (size_t i = 0; i < plain.size(); ++i) {
        if (plain[i] == 0) {
            end = i;
            break;
        }
    }
    out.assign(reinterpret_cast<const char*>(plain.data()), end);
    return true;
}

}  // namespace snowgraved::config
