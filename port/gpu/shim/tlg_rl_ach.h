// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: trophies to RecompLauncher's achievements (issue #140). Our own code for their open channel
// format (Recomp Achievements, docs/SPEC.md "The channel", version 1); their library is not used.
//
// Only when RecompLauncher started the game: it sets RL_SESSION to a pipe name (Windows) or a socket
// path (Linux). Our launcher passes the environment on, so both start choices work. Without
// RL_SESSION nothing runs. We send ids only; RecompLauncher hosts the list with the names, so
// players need no trophy key:
//   hello   {"t":"hello","sdk":..,"console":"ps4","memory":false,"game":..}
//   native  {"t":"native","id":N}                 a new unlock (game ids 1.., ours 1000 and 1001)
//   native  {"t":"native","id":N,"earlier":true}  unlocked before this session (sent after hello)
// From RecompLauncher only "quiet" is read: it shows its own pop-up, so ours stays off.
#pragma once

namespace TlgRlAch {
// After TlgTrophy::Setup (the store is read). Starts the link thread when RL_SESSION is set.
void Start();
// RecompLauncher shows the unlock pop-ups itself (it sent "quiet").
bool Quiet();
} // namespace TlgRlAch
