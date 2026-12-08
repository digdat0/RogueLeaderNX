// RL-NX: Stage 36 operational input actions; callable from the GCC-built minus menu.
#pragma once
namespace rt::input {
void tapeAction(bool replay);
const char* tapeStatus(bool replay);
void tapePoll(bool blocked, double viRate);
}
