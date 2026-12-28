// What other files use from leave_out_logic.cpp.
#pragma once

#include "multiview/common.h"

namespace mv12test {

void leave_out_logic_checks();
// A shader's hash as the service names pipelines by it (FNV-1a 64 of its bytecode), as "hash:" takes it.
uint64_t shader_hash(const std::vector<uint8_t>& code);
std::string hash_key(const std::vector<uint8_t>& code);
// The last "leave out: in force: set" line, its set number and draws/dispatches left out (-1: no such line).
struct InForce {
    std::string line;
    int set = -1;
    long long draws = -1, dispatches = -1;
};
InForce leave_in_force();
// The frozen list's number of the pipeline whose first hash (vs or cs) is `hash`, from the last list line naming it.
int leave_list_number(uint64_t hash);

}  // namespace mv12test
