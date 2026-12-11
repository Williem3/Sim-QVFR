// Is an ini key one the code reads? The words every lower-case string literal in src holds (collected at build time by
// cmake/ini_known_words.cmake): a key no literal holds is read by no code (a misspelt or renamed key a launch file wrote,
// a test run's gate_first for acc_api_gate_first). Wider than the keys (any literal counts), so it never calls a real key
// unknown; a misspelling that happens to be some other literal passes.
#pragma once

namespace simqvfr {

bool ini_key_known(const char* key);
int ini_known_word_count();

}  // namespace simqvfr
