// PS5 OLED Protector - shared constants for the payload (standby_daemon.cpp) and its ShellUI module (standby_shellui.cpp).
// GPL-3.0. Injection and Mono approach from LiveShell (ZiZc3/LiveShell) and OnionHEN (aydencharles/onionHEN).
#pragma once

#define STANDBY_VERSION "1.0.2"
#define STANDBY_BUILD   STANDBY_VERSION "+1"  // module and payload must match: bump on every test build (no spaces)

// UDP on 127.0.0.1 between the payload and the module (no files written from inside ShellUI).
//   payload -> module (kUiPort):  "C <idle_s> <hold 0/1> <off 0/1> <warn_s> <game 0/1> <test 0/1> <rest_to_off 0/1>"  every second
//                                 "R"  retire (a newer payload took over: stop drawing, free the port)
//                                 "O"  turn the PS5 off now (through ShellUI's PowerManager)
//   module -> payload (kDaemonPort): "S <shown 0/1> <shown_since> <last_input> <pad_ok 0/1> <build>" every second
//                                    "L <text>"  log line
//                                    "P"  the module could not turn the PS5 off: payload tries sceSystemServiceRequestPowerOff
constexpr int kUiPort     = 9077;
constexpr int kDaemonPort = 9078;
constexpr int kWebPort    = 8110;  // status page, /quit

#define STANDBY_DIR "/data/standby"
