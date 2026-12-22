// What other files use from logic_pure.cpp.
#pragma once

#include "multiview/common.h"

namespace mv12test {

std::wstring proc_temp(const wchar_t* name);
int log_count(const char* needle);
int log_count_here(const char* needle);
std::string log_last(const char* needle);
std::shared_ptr<std::atomic<bool>> watch_release(ID3D12Object* o);
std::string log_last_here(const char* needle);
int log_print(const char* needle, int skip = 0);
void logic_checks();
void placement_checks();

}  // namespace mv12test
