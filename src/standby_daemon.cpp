/*
 * standby_daemon.cpp - PS5 OLED Protector, the payload you load (ps5-oled-protector.elf).
 *
 *   - injects standby_shellui.elf (embedded) into SceShellUI and again after every ShellUI restart, waiting for
 *     ZhiThemes / OnionHEN-style modules to go in first so the hooks chain in a stable order
 *   - tells the module how long to wait (idle, or game_idle while a game is open) and holds the standby screen off
 *     while a video plays: system playback flags (official apps) or the logs of homebrew players (SmartTube,
 *     Stremio Plus, YTMS), with a CPU fallback
 *   - turns the PS5 off once the standby screen has been up for power_off seconds, never while a game is open,
 *     with a countdown on the standby screen that any button cancels
 *   - rest_to_off: when the PS5 starts going into rest mode (TV off over HDMI-CEC, power menu, timers), turns it off
 *     instead, because rest mode ends the jailbreak and the payloads with it
 *
 * Files: /data/standby/config.ini (settings), /data/standby/off (exists = paused), /data/standby/standby.log
 * Status: http://<ps5>:8110/   (/test, /pause, /resume, /quit)
 *
 * GPL-3.0. Injection approach from LiveShell (ZiZc3/LiveShell) and OnionHEN (aydencharles/onionHEN).
 */
#include "standby.hpp"
#include "standby_logic.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <initializer_list>
#include <mutex>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#include <ps5/kernel.h>

#include "onion/log.h"
#include "onion/proc_query.h"

extern "C" {
bool      Inject_Toolbox(int pid, uint8_t* elf);
int       pt_detach(pid_t pid, int sig);
uintptr_t set_ucred_to_ptrace(void);
uintptr_t set_proc_authid(pid_t pid, uintptr_t new_authid);
int       sceSystemServiceGetAppIdOfRunningBigApp(void);
int       sceSystemServiceGetAppTitleId(int app_id, char* title_id);
int       sceSystemServiceRequestPowerOff(void);
int       sceKernelOpenEventFlag(intptr_t* event_flag, const char* name);
int       sceKernelPollEventFlag(intptr_t event_flag, uint64_t bits, unsigned int wait_mode, uint64_t* result);
int       sceKernelCloseEventFlag(intptr_t event_flag);
int       sceKernelSendNotificationRequest(int, void*, size_t, int);
extern uint8_t standby_shellui_elf_start[];
}

__asm__(".section .rodata\n"
        ".global standby_shellui_elf_start\n"
        ".type   standby_shellui_elf_start, @object\n"
        ".align  16\n"
        "standby_shellui_elf_start:\n"
        ".incbin \"" STANDBY_SHELLUI_ELF "\"\n"
        ".previous\n");

using standby::Config;

namespace {

constexpr const char* kConfigFile = STANDBY_DIR "/config.ini";
constexpr const char* kPauseFile  = STANDBY_DIR "/off";
constexpr const char* kLogFile    = STANDBY_DIR "/standby.log";
constexpr const char* kStremioLog = "/data/Stremio/log.txt";
constexpr const char* kBuild      = STANDBY_BUILD;

std::atomic<bool> g_running {true};
std::atomic<time_t> g_test_until {0};  // /test: standby screen now + countdown, never turns off
constexpr int kTestSeconds = 40;
std::mutex        g_lock;  // everything below that the web thread reads

// ---- log -----------------------------------------------------------------------------------------
std::mutex g_log_lock;

void logf(const char* fmt, ...) {
	std::lock_guard<std::mutex> lock(g_log_lock);
	struct stat st {};
	if (stat(kLogFile, &st) == 0 && st.st_size > 512 * 1024) rename(kLogFile, STANDBY_DIR "/standby.old.log");
	FILE* f = fopen(kLogFile, "a");
	if (f == nullptr) return;
	const time_t t = time(nullptr);
	tm local {};
	localtime_r(&t, &local);
	fprintf(f, "%02d-%02d %02d:%02d:%02d ", local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

void notify(const char* text) {
	struct {
		char useless[45];
		char message[3075];
	} req {};
	snprintf(req.message, sizeof(req.message), "%s", text);
	sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

bool exists(const char* p) {
	struct stat st {};
	return stat(p, &st) == 0;
}

// ---- config ----------------------------------------------------------------------------------------
Config g_cfg;
time_t g_cfg_mtime = -1;

constexpr const char* kDefaultConfig =
    "# PS5 OLED Protector settings. Saved changes apply within a few seconds.\n"
    "idle=60            # seconds without input before the standby screen shows (Home, apps, video apps)\n"
    "game_idle=180      # the same while a game is open (game cutscenes can't be detected)\n"
    "power_off=600      # seconds the standby screen shows before the PS5 turns off; 0 = never. Never while a game is open\n"
    "warn=30            # countdown on the standby screen before turning off (any button cancels)\n"
    "rest_to_off=1      # 1 = when the PS5 starts going into rest mode, turn it off instead\n"
    "media_apps=PPSA98260,PPSA74126,PPSA01651,YTMS00000   # video apps (not games): SmartTube, Stremio Plus, YouTube, YTMS\n";

void load_config() {
	struct stat st {};
	if (stat(kConfigFile, &st) != 0) {
		if (FILE* f = fopen(kConfigFile, "w")) {
			fputs(kDefaultConfig, f);
			fclose(f);
		}
		if (stat(kConfigFile, &st) != 0) return;
	}
	if (st.st_mtime == g_cfg_mtime) return;
	g_cfg_mtime = st.st_mtime;
	char  text[4096] = "";
	FILE* f          = fopen(kConfigFile, "r");
	if (f == nullptr) return;
	const size_t n = fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	text[n] = 0;
	Config c;
	standby::parse_config(text, c);
	std::lock_guard<std::mutex> lock(g_lock);
	g_cfg = c;
	logf("config: idle %d, game_idle %d, power_off %d, warn %d, rest_to_off %d, media_apps %s", c.idle, c.game_idle,
	     c.power_off, c.warn, c.rest_to_off ? 1 : 0, c.media_apps);
}

// ---- video detection ---------------------------------------------------------------------------------
constexpr int kVideoBits = 0x2 | 0x10;  // SceSystemStateMgrStatus: MEDIA_PLAYBACK_MODE | TICK_VIDEO_PLAYBACK

bool system_playback() {
	static intptr_t flag  = -1;
	static bool     tried = false;
	if (!tried) {
		tried = true;
		if (sceKernelOpenEventFlag(&flag, "SceSystemStateMgrStatus") != 0) flag = -1;
	}
	if (flag < 0) return false;
	uint64_t v = 0;
	return sceKernelPollEventFlag(flag, UINT64_MAX, 2 /* OR */, &v) == 0 && (v & kVideoBits);
}

// CPU ms per second of the busiest eboot.bin (the open app); -1 = none or no data yet.
long app_cpu_ms() {
	static int      pid     = 0;
	static uint64_t prev_us = 0;
	static time_t   prev_t  = 0;
	int    mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
	size_t len    = 0;
	if (sysctl(mib, 3, nullptr, &len, nullptr, 0)) return -1;
	len += 16 * 1024;
	char* buf = static_cast<char*>(malloc(len));
	if (buf == nullptr) return -1;
	if (sysctl(mib, 3, buf, &len, nullptr, 0)) {
		free(buf);
		return -1;
	}
	int      best_pid = 0;
	uint64_t best_us  = 0;
	for (size_t o = 0; o + sizeof(int) <= len;) {  // PS5 entries are bigger than FreeBSD's: step by ki_structsize
		auto* p = reinterpret_cast<kinfo_proc*>(buf + o);
		if (p->ki_structsize <= 0 || o + p->ki_structsize > len) break;
		if (!strcmp(p->ki_comm, "eboot.bin") && p->ki_runtime >= best_us) {
			best_pid = p->ki_pid;
			best_us  = p->ki_runtime;
		}
		o += p->ki_structsize;
	}
	free(buf);
	const time_t now = time(nullptr);
	const long   ms  = (best_pid && best_pid == pid && now > prev_t) ? static_cast<long>((best_us - prev_us) / 1000 / (now - prev_t)) : -1;
	pid     = best_pid;
	prev_us = best_us;
	prev_t  = now;
	return ms;
}

constexpr int    kMaxLogs = 16, kAnchor = 256, kFrozenS = 25, kCpuPlay = 170, kYtmsCpuPlay = 100, kStremioHold = 35;
struct LogTail {
	char   path[160];
	size_t tail_len;
	char   tail[kAnchor];
	time_t last_new;
};
LogTail g_logs[kMaxLogs];

// New text in a player's log shows playback? The first look at a log only records where it ends.
bool log_shows_playback(const char* path, const char* tag, int paren, bool* frozen) {
	struct stat st {};
	if (stat(path, &st) != 0) return false;
	int  i     = 0;
	bool first = false;
	for (; i < kMaxLogs; i++)
		if (!strcmp(g_logs[i].path, path)) break;
	if (i == kMaxLogs) {
		for (i = 0; i < kMaxLogs && g_logs[i].path[0]; i++) {}
		if (i == kMaxLogs) i = 0;
		snprintf(g_logs[i].path, sizeof(g_logs[i].path), "%s", path);
		g_logs[i].tail_len = 0;
		g_logs[i].last_new = time(nullptr);
		first              = true;
	}
	static char buf[16385];
	FILE*       f = fopen(path, "rb");
	if (f == nullptr) return false;
	if (st.st_size > 16384) fseek(f, st.st_size - 16384, SEEK_SET);
	const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	for (size_t k = 0; k < n; k++)
		if (!buf[k]) buf[k] = ' ';
	const char*  p  = standby::new_part(buf, n, g_logs[i].tail, g_logs[i].tail_len);
	const size_t tl = n < kAnchor ? n : kAnchor;
	memcpy(g_logs[i].tail, buf + n - tl, tl);
	g_logs[i].tail_len = tl;
	if (p) g_logs[i].last_new = time(nullptr);
	if (frozen) *frozen = time(nullptr) - g_logs[i].last_new >= kFrozenS;
	return !first && p && standby::chunk_shows_playback(p, tag, paren);
}

char   g_video_who[64] = "";
bool   g_video         = false;
long   g_cpu           = -1;

// Checked every 2 s. Video = system playback flags, or new frames in a homebrew player's log (12 s grace),
// or Stremio's 30 s frame summary (held 35 s), or a player whose log stopped being written but whose CPU says decoding.
void check_video() {
	static time_t last = 0, stremio_until = 0;
	char          who[64] = "";
	const long    cpu     = app_cpu_ms();
	const time_t  now     = time(nullptr);
	if (system_playback()) {
		snprintf(who, sizeof(who), "system player");
		last = now;
	}
	if (DIR* d = opendir("/mnt/sandbox")) {
		while (dirent* e = readdir(d)) {
			const size_t len = strlen(e->d_name);
			if (len < 5 || strcmp(e->d_name + len - 4, "_000")) continue;
			char p[192], yd[160];
			snprintf(yd, sizeof(yd), "/mnt/sandbox/%s/download0/ytms", e->d_name);
			if (exists(yd)) {  // YTMS: logs only "[player] opening streams" when a video starts, then CPU
				snprintf(p, sizeof(p), "%s/log/app.log", yd);
				const bool started = log_shows_playback(p, "[player] opening streams", 2, nullptr);
				if (started || cpu >= kYtmsCpuPlay) {
					snprintf(who, sizeof(who), "%.40s%s", e->d_name, started ? "" : " (cpu)");
					last = now;
				}
				continue;
			}
			snprintf(p, sizeof(p), "/mnt/sandbox/%s/download0/hui/dev/yt.log", e->d_name);
			bool frozen = false;
			if (log_shows_playback(p, "texture upload (", 1, &frozen)) {
				snprintf(who, sizeof(who), "%.40s", e->d_name);
				last = now;
			} else if (frozen && cpu >= kCpuPlay) {
				snprintf(who, sizeof(who), "%.40s (cpu)", e->d_name);
				last = now;
			}
		}
		closedir(d);
	}
	if (log_shows_playback(kStremioLog, "plane_transfer {frames=", 0, nullptr)) {
		snprintf(who, sizeof(who), "Stremio");
		last          = now;
		stremio_until = now + kStremioHold;
	}
	if (!who[0] && now <= stremio_until) snprintf(who, sizeof(who), "Stremio");
	const bool playing = (last && now - last <= 12) || now <= stremio_until;
	std::lock_guard<std::mutex> lock(g_lock);
	if (playing != g_video) logf("video %s %s", playing ? "playing:" : "stopped", who);
	g_video = playing;
	g_cpu   = cpu;
	if (who[0]) snprintf(g_video_who, sizeof(g_video_who), "%s", who);
}

// ---- open app ---------------------------------------------------------------------------------------
char g_title[16] = "";
bool g_game      = false;

void check_app() {
	char      title[16] = "";
	const int app       = sceSystemServiceGetAppIdOfRunningBigApp();
	if (app > 0 && sceSystemServiceGetAppTitleId(app, title) != 0) title[0] = 0;
	title[sizeof(title) - 1] = 0;
	std::lock_guard<std::mutex> lock(g_lock);
	const bool game = standby::is_game(title, g_cfg.media_apps);
	if (strcmp(title, g_title) != 0) logf("open app: %s (%s)", title[0] ? title : "none", game ? "game" : "not a game");
	snprintf(g_title, sizeof(g_title), "%s", title);
	g_game = game;
}

// ---- power state + rest -> off ---------------------------------------------------------------------------
// Event flag "SceSystemStateMgrInfo", low 16 bits: 1000 awake, 300 going to rest, 500 rest (read as OnionHEN does).
std::atomic<unsigned> g_power {1000};
std::atomic<bool>     g_rest_to_off {true};

void power_off_service(const char* why) {
	logf("turning the PS5 off (system service): %s", why);
	const int rc = sceSystemServiceRequestPowerOff();
	logf("power off request rc=0x%x", rc);
}

bool module_ready_for_off();
void send_ui(const char* text);

// sceSystemServiceRequestPowerOff returns 0 and does nothing on 13.60: the module turns the PS5 off through
// ShellUI's PowerManager instead; the service call is only used when no module of this build is running.
void power_off(const char* why) {
	if (module_ready_for_off()) {
		logf("turning the PS5 off: %s", why);
		send_ui("O");
	} else {
		power_off_service(why);
	}
}

void* power_thread(void*) {
	intptr_t flag     = -1;
	unsigned last     = 1000;
	bool     asked    = false;
	while (g_running) {
		usleep(100 * 1000);
		if (flag < 0 && sceKernelOpenEventFlag(&flag, "SceSystemStateMgrInfo") != 0) {
			flag = -1;
			sleep(5);
			continue;
		}
		uint64_t bits = 0;
		if (sceKernelPollEventFlag(flag, UINT64_MAX, 2, &bits) != 0) {
			sceKernelCloseEventFlag(flag);
			flag = -1;
			continue;
		}
		const unsigned state = static_cast<unsigned>(bits & 0xffff);
		if (state != last) {
			logf("power state %u -> %u", last, state);
			last = state;
		}
		g_power = state;
		if ((state == 300 || state == 500) && !asked && g_rest_to_off) {  // not affected by pause: rest is never wanted
			asked = true;  // once per rest attempt
			power_off("the PS5 is going into rest mode (rest_to_off=1)");
		} else if (state == 1000) {
			asked = false;
		}
	}
	return nullptr;
}

// ---- the ShellUI module ---------------------------------------------------------------------------------
int    g_udp = -1;
time_t g_mod_seen = 0, g_mod_since = 0, g_mod_input = 0;
bool   g_mod_shown = false, g_mod_pad = false;
char   g_mod_build[80] = "";
pid_t  g_ui_pid = 0, g_injected_pid = 0;
time_t g_ui_first_seen = 0, g_injected_at = 0, g_retire_sent = 0;
int    g_attempts = 0;
char   g_inject_note[128] = "waiting for ShellUI";

bool open_udp() {
	g_udp = socket(AF_INET, SOCK_DGRAM, 0);
	if (g_udp < 0) return false;
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kDaemonPort);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(g_udp, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) return false;
	fcntl(g_udp, F_SETFL, fcntl(g_udp, F_GETFL, 0) | O_NONBLOCK);
	return true;
}

void send_ui(const char* text) {
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kUiPort);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	(void)sendto(g_udp, text, strlen(text), 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
}

void read_module() {
	char buf[512];
	for (;;) {
		const ssize_t n = recv(g_udp, buf, sizeof(buf) - 1, 0);
		if (n <= 0) break;
		buf[n] = 0;
		if (buf[0] == 'L') {
			logf("ui: %s", buf + 2);
		} else if (buf[0] == 'P') {  // the module's PowerManager call failed: last try
			power_off_service("the home screen could not turn it off");
		} else if (buf[0] == 'S') {
			int  shown = 0, pad = 0;
			long since = 0, input = 0;
			char build[80] = "";
			if (sscanf(buf + 1, "%d %ld %ld %d %79s", &shown, &since, &input, &pad, build) >= 4) {
				std::lock_guard<std::mutex> lock(g_lock);
				g_mod_seen  = time(nullptr);
				g_mod_shown = shown != 0;
				g_mod_since = since;
				g_mod_input = input;
				g_mod_pad   = pad != 0;
				snprintf(g_mod_build, sizeof(g_mod_build), "%s", build);
			}
		}
	}
}

bool module_live(time_t now) { return g_mod_seen != 0 && now - g_mod_seen <= 5; }
bool module_ready_for_off() {
	std::lock_guard<std::mutex> lock(g_lock);
	return module_live(time(nullptr)) && strcmp(g_mod_build, kBuild) == 0;
}

bool tcp_answers(int port) {
	const int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return false;
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(static_cast<uint16_t>(port));
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	timeval tv {1, 0};
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	const bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
	close(s);
	return ok;
}

// A fresh ShellUI is patched by kstuff once its trophy libraries are mapped: inject only after that (LiveShell
// froze ShellUI injecting earlier). true = ready.
bool shellui_libs_ready(pid_t pid) {
	for (const char* name : {"libSceNpTrophy.sprx", "libSceNpTrophy2.sprx"}) {
		uint32_t handle = 0xffffffffu;
		if (kernel_dynlib_handle(pid, name, &handle) != 0 || handle == 0xffffffffu) return false;
	}
	return true;
}

// Another module in this ShellUI that must hook first: ZhiThemes (its theme web server on 4444 runs inside
// ShellUI, so it answers only once ZhiThemes is in). Waits at most 90 s from the first sight of this ShellUI.
// Its own start (injection, Home reload, theme) must be over first: two modules going into a fresh ShellUI within
// a second or two crashed it ~16 s later on 2026-12-20 ("something went wrong with the system software"), so
// inject only once 4444 has answered for 45 s in a row.
time_t g_zt_up_since = 0;
bool others_ready(time_t now) {
	if (!exists("/data/ZhiThemes")) return true;
	if (!tcp_answers(4444)) {
		g_zt_up_since = 0;
		return now - g_ui_first_seen >= 120;
	}
	if (g_zt_up_since == 0) g_zt_up_since = now;
	return now - g_zt_up_since >= 45;
}

// Crash guard (2026-12-20 23:29): ShellUI died ~30 s after each injection and the daemon injected again into
// every new ShellUI = crash loop (each crash also killed Home Hider and dropped ZhiThemes). If ShellUI restarts
// within 180 s of an injection into it, never inject again until the payload is started again.
bool g_crash_guard = false;

void manage_module(time_t now) {
	const pid_t pid = onion_find_pid("SceShellUI");
	if (pid <= 0) {
		snprintf(g_inject_note, sizeof(g_inject_note), "ShellUI not running");
		return;
	}
	if (pid != g_ui_pid) {
		if (g_ui_pid != 0) logf("ShellUI restarted: pid %d -> %d", static_cast<int>(g_ui_pid), static_cast<int>(pid));
		if (g_ui_pid != 0 && g_injected_pid == g_ui_pid && now - g_injected_at <= 180 && !g_crash_guard) {
			g_crash_guard = true;
			logf("ShellUI restarted %ld s after the module went in: not injecting again (crash guard, restart the payload to retry)",
			     static_cast<long>(now - g_injected_at));
		}
		g_ui_pid        = pid;
		g_ui_first_seen = now;
		g_attempts      = 0;
		g_zt_up_since   = 0;
	}
	if (module_live(now)) {
		if (strcmp(g_mod_build, kBuild) == 0) {
			snprintf(g_inject_note, sizeof(g_inject_note), "module running");
			return;
		}
		// An older build of the module: ask it to step aside, then inject ours once it has gone quiet.
		if (g_retire_sent == 0 || now - g_retire_sent > 10) {
			logf("module %s is an older build: retiring it", g_mod_build);
			send_ui("R");
			g_retire_sent = now;
		}
		snprintf(g_inject_note, sizeof(g_inject_note), "retiring older module");
		return;
	}
	if (g_crash_guard) {
		snprintf(g_inject_note, sizeof(g_inject_note), "stopped: ShellUI restarted soon after injecting (crash guard), see log");
		return;
	}
	if (g_power != 1000) return;  // never inject while going to / in rest
	if (g_injected_pid == pid && now - g_injected_at < 20) return;  // just injected: give it time to report
	if (g_attempts >= 2) {
		snprintf(g_inject_note, sizeof(g_inject_note), "module did not start in ShellUI %d (2 tries), see log", static_cast<int>(pid));
		return;
	}
	if (!shellui_libs_ready(pid) || now - g_ui_first_seen < 5) {
		snprintf(g_inject_note, sizeof(g_inject_note), "waiting for ShellUI to finish starting");
		return;
	}
	if (!others_ready(now)) {
		snprintf(g_inject_note, sizeof(g_inject_note), "waiting for ZhiThemes to load first");
		return;
	}
	g_attempts++;
	logf("injecting the module into ShellUI pid %d (try %d)", static_cast<int>(pid), g_attempts);
	const bool ok   = Inject_Toolbox(static_cast<int>(pid), standby_shellui_elf_start);
	g_injected_pid  = pid;
	g_injected_at   = now;
	g_retire_sent   = 0;
	logf("injection %s", ok ? "done" : "FAILED");
	snprintf(g_inject_note, sizeof(g_inject_note), ok ? "module injected, starting" : "injection failed");
}

// ---- status page --------------------------------------------------------------------------------------
int g_web = -1;

void status_text(char* out, size_t n) {
	std::lock_guard<std::mutex> lock(g_lock);
	const time_t now   = time(nullptr);
	const bool   live  = module_live(now);
	const long   shown = live && g_mod_shown ? static_cast<long>(now - g_mod_since) : -1;
	snprintf(out, n,
	         "PS5 OLED Protector %s (%s)\n"
	         "paused: %s\n"
	         "module: %s%s (%s)\n"
	         "standby screen: %s\n"
	         "last input: %s%ld s ago\n"
	         "open app: %s (%s)\n"
	         "video: %s %s (app cpu %ld ms/s)\n"
	         "power state: %u\n"
	         "settings: idle %d s, game_idle %d s, power_off %d s, warn %d s, rest_to_off %d\n",
	         STANDBY_VERSION, kBuild, exists(kPauseFile) ? "YES (/data/standby/off)" : "no", live ? "running " : "not running ",
	         live ? g_mod_build : "", g_inject_note, shown >= 0 ? "SHOWN" : "hidden", g_mod_input ? "" : "never, ",
	         g_mod_input ? static_cast<long>(now - g_mod_input) : 0L, g_title[0] ? g_title : "none",
	         g_game ? "game: no power off" : "not a game", g_video ? "PLAYING" : "not playing", g_video ? g_video_who : "", g_cpu,
	         g_power.load(), g_cfg.idle, g_cfg.game_idle, g_cfg.power_off, g_cfg.warn, g_cfg.rest_to_off ? 1 : 0);
	if (shown >= 0) {
		const size_t l = strlen(out);
		snprintf(out + l, n - l, "standby shown for %ld s\n", shown);
	}
}

bool open_web() {
	g_web = socket(AF_INET, SOCK_STREAM, 0);
	if (g_web < 0) return false;
	int one = 1;
	setsockopt(g_web, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kWebPort);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(g_web, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(g_web, 4) != 0) {
		close(g_web);
		g_web = -1;
		return false;
	}
	return true;
}

void serve_one() {
	const int c = accept(g_web, nullptr, nullptr);
	if (c < 0) return;
	char    req[512] = "";
	timeval tv {1, 0};
	setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)recv(c, req, sizeof(req) - 1, 0);
	char body[2048];
	if (!strncmp(req, "GET /quit", 9)) {
		snprintf(body, sizeof(body), "PS5 OLED Protector stopping\n");
		g_running = false;
	} else if (!strncmp(req, "GET /test", 9)) {
		g_test_until = time(nullptr) + kTestSeconds;
		logf("test: standby screen and countdown for %d s (the PS5 stays on)", kTestSeconds);
		snprintf(body, sizeof(body), "test: the standby screen shows now for %d s with a countdown; the PS5 will NOT turn off. Any button ends it.\n", kTestSeconds);
	} else if (!strncmp(req, "GET /pause", 10)) {
		if (FILE* f = fopen(kPauseFile, "w")) fclose(f);
		snprintf(body, sizeof(body), "paused\n");
	} else if (!strncmp(req, "GET /resume", 11)) {
		unlink(kPauseFile);
		snprintf(body, sizeof(body), "resumed\n");
	} else {
		status_text(body, sizeof(body));
	}
	char      head[160];
	const int bl = static_cast<int>(strlen(body));
	const int hl = snprintf(head, sizeof(head), "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", bl);
	(void)send(c, head, hl, 0);
	(void)send(c, body, bl, 0);
	close(c);
}

// An earlier copy of this payload (payloads can't be killed safely): ask it to quit over its status port.
void stop_previous() {
	if (!tcp_answers(kWebPort)) return;
	const int s = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kWebPort);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (s >= 0 && connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
		const char* q = "GET /quit HTTP/1.0\r\n\r\n";
		(void)send(s, q, strlen(q), 0);
		char tmp[128];
		timeval tv {2, 0};
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)recv(s, tmp, sizeof(tmp), 0);
	}
	if (s >= 0) close(s);
	logf("asked the running copy to stop");
}

}  // namespace

int main() {
	mkdir(STANDBY_DIR, 0777);
	signal(SIGPIPE, SIG_IGN);
	logf("PS5 OLED Protector %s starting", kBuild);
	unlink(STANDBY_DIR "/inject.log");
	onion_log_configure("standby", STANDBY_DIR "/inject.log");
	stop_previous();
	bool ports = false;
	for (int i = 0; i < 40 && !ports; i++) {  // the old copy closes its ports within a second or two
		if (g_web < 0) open_web();
		if (g_udp < 0 && !open_udp()) {
			close(g_udp);
			g_udp = -1;
		}
		ports = g_web >= 0 && g_udp >= 0;
		if (!ports) usleep(250 * 1000);
	}
	if (!ports) {
		logf("ports %d/%d busy: another copy is still running, exiting", kWebPort, kDaemonPort);
		return 0;
	}
	load_config();
	g_rest_to_off = g_cfg.rest_to_off;
	pthread_t pt;
	pthread_create(&pt, nullptr, power_thread, nullptr);
	notify("PS5 OLED Protector " STANDBY_VERSION " loaded");

	time_t next_video = 0, last_tick = 0, last_off_try = 0;
	while (g_running) {
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(g_web, &rf);
		FD_SET(g_udp, &rf);
		timeval tv {0, 250 * 1000};
		const int maxfd = g_web > g_udp ? g_web : g_udp;
		if (select(maxfd + 1, &rf, nullptr, nullptr, &tv) > 0) {
			if (FD_ISSET(g_udp, &rf)) read_module();
			if (FD_ISSET(g_web, &rf)) serve_one();
		}
		const time_t now = time(nullptr);
		if (now == last_tick) continue;
		last_tick = now;
		load_config();
		g_rest_to_off = g_cfg.rest_to_off;
		if (g_power != 1000) continue;
		if (now >= next_video) {
			check_video();
			next_video = now + 2;
		}
		check_app();
		manage_module(now);

		// What the module should do this second, and the power-off countdown.
		const bool paused = exists(kPauseFile);
		long       shown_for;
		bool       live, game, video;
		Config     cfg;
		{
			std::lock_guard<std::mutex> lock(g_lock);
			live      = module_live(now);
			shown_for = live && g_mod_shown && g_mod_since > 0 ? static_cast<long>(now - g_mod_since) : -1;
			game      = g_game;
			video     = g_video;
			cfg       = g_cfg;
		}
		const standby::PowerStep step = standby::power_step(shown_for, cfg, game, paused, live);
		const long test_left = static_cast<long>(g_test_until.load() - now);
		const bool test      = test_left > 0;
		const int  warn_left = test ? (test_left <= cfg.warn ? static_cast<int>(test_left) : 0) : step.warn_left;
		char cmd[96];
		snprintf(cmd, sizeof(cmd), "C %d %d %d %d %d %d %d", game ? cfg.game_idle : cfg.idle, video ? 1 : 0, paused ? 1 : 0,
		         warn_left, game ? 1 : 0, test ? 1 : 0, cfg.rest_to_off ? 1 : 0);
		if (strcmp(g_mod_build, kBuild) == 0 || !module_live(now)) send_ui(cmd);
		if (step.off_now && !test && now - last_off_try > 60) {
			last_off_try = now;
			char why[96];
			snprintf(why, sizeof(why), "standby screen up for %ld s, no game open", shown_for);
			power_off(why);
		}
	}
	logf("stopped");
	close(g_web);
	close(g_udp);
	usleep(500 * 1000);
	return 0;
}
