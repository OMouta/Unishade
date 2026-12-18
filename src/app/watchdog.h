#pragma once

#include <functional>
#include <string>

// Writes to the log when the main loop stops coming round, with what the main thread was doing and, on Windows, its
// stack. The overlay is drawn on the main thread, so while the loop is stuck the overlay's last picture stays over the
// game.
namespace watchdog
{
// What the main thread does from here on, for the log if it gets stuck in it, and what it does it to, such as an
// effect's file, which can be empty. The stage is kept rather than copied, so it is a string literal.
void Stage(const char* stage, const std::string& detail = {});

// The main loop came round.
void Beat();

// Starts watching the main loop, from the main thread. stuck is called on the watching thread with true once the loop
// has not come round for a few seconds, and with false when it does again.
void Start(std::function<void(bool stuck)> stuck);
void Stop();
} // namespace watchdog
