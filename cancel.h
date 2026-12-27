#pragma once
#include <atomic>
#include <stdexcept>
inline thread_local std::atomic_bool* synthesisCancelled=nullptr;
inline void CheckSynthesisCancelled(){if(synthesisCancelled && synthesisCancelled->load())throw std::runtime_error("cancelled");}
