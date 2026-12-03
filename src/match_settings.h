// NBA JAM: On Fire Edition - the Match tab's rows (the F10 panel's match options).
//
// See match_settings.cpp.

#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct NbaMatchRow {
  std::string name;
  std::vector<std::string> choices;
  int at = 0;
};

// The tab's rows as they stand (any thread).
std::vector<NbaMatchRow> NbaMatchRows();
size_t NbaMatchRowCount();

// Pick a choice on a row; it reaches the game on the panel's next frame and is saved.
void NbaMatchSet(int row, int at);

// Every row back to the game's own.
void NbaMatchReset();
