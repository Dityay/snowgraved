#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace snowgraved::crypto {

// Decrypts AES-128-CBC (NoPadding, key = IV = "thermalopenssl.h") and strips trailing NULs.
bool decrypt(const std::vector<uint8_t>& data, std::vector<uint8_t>& out, std::string& err);

// Encrypts AES-128-CBC (zero-padded to 16-byte block boundary) for unit testing.
std::vector<uint8_t> encrypt_for_test(const std::vector<uint8_t>& plain);

}  // namespace snowgraved::crypto
