#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <array>
#include <filesystem>
#include <vector>
#include <cstdint>
#include <climits>
#include <stdexcept>
#include <cstring>
#include <fstream>
#include <cmath>
#include <algorithm>
#pragma comment(lib,"bcrypt.lib")
namespace mazzle::voice_cache {
inline std::array<uint8_t,32> digest(const void* data,size_t bytes) {
    std::array<uint8_t,32> hash{};
    if(bytes>ULONG_MAX || BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,
        (PUCHAR)data,ULONG(bytes),hash.data(),ULONG(hash.size()))<0)
        throw std::runtime_error("Voice cache hash failed");
    return hash;
}
inline std::string hex(const std::array<uint8_t,32>& hash) {
    const char* digits="0123456789abcdef";std::string text;
    for(auto byte:hash){text+=digits[byte>>4];text+=digits[byte&15];}return text;
}
}
