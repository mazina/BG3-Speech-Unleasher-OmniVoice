#pragma once
#include "speech.h"
#include <span>
class VoiceStore {
 struct Impl;std::unique_ptr<Impl> impl;
public:
 VoiceStore(std::filesystem::path root,std::filesystem::path assets);
 ~VoiceStore();
 uint64_t install(std::string id,std::span<uint8_t const> bytes);
 Json poll(uint64_t id);
 Json list();
 void reset();
};
