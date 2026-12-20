// PS5 OLED Protector - pure decision logic (no PS5 calls), shared by the payload and the host tests (tests/test_logic.cpp).
// GPL-3.0.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace standby {

struct Config {
	int  idle        = 60;   // s without input before the standby screen (Home, apps, video apps)
	int  game_idle   = 180;  // the same while a game is open (cutscenes can't be detected)
	int  power_off   = 300;  // s the standby screen shows before the PS5 turns off; 0 = never
	int  warn        = 30;   // countdown shown on the standby screen before turning off
	bool rest_to_off = true; // the PS5 starts going into rest mode -> turn it off instead
	bool thumbs      = true; // empty SmartTube's thumbnail cache when it passes 1500 files
	char media_apps[512] = "PPSA98260,PPSA74126,PPSA01651,YTMS00000";
};

inline int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// "key=value" lines; '#' starts a comment; unknown keys are ignored.
inline void parse_config(const char* text, Config& c) {
	char line[600];
	while (text != nullptr && *text) {
		size_t n = strcspn(text, "\n");
		size_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
		memcpy(line, text, k);
		line[k] = 0;
		text += n + (text[n] == '\n' ? 1 : 0);
		if (char* hash = strchr(line, '#')) *hash = 0;
		char* eq = strchr(line, '=');
		if (eq == nullptr) continue;
		*eq = 0;
		char* key = line;
		char* val = eq + 1;
		auto trim = [](char* s) {
			while (*s == ' ' || *s == '\t') s++;
			char* e = s + strlen(s);
			while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
			return s;
		};
		key = trim(key);
		val = trim(val);
		if (!strcmp(key, "idle")) c.idle = clamp_int(atoi(val), 10, 3600);
		else if (!strcmp(key, "game_idle")) c.game_idle = clamp_int(atoi(val), 10, 3600);
		else if (!strcmp(key, "power_off")) c.power_off = atoi(val) <= 0 ? 0 : clamp_int(atoi(val), 60, 24 * 3600);
		else if (!strcmp(key, "warn")) c.warn = clamp_int(atoi(val), 5, 120);
		else if (!strcmp(key, "rest_to_off")) c.rest_to_off = atoi(val) != 0;
		else if (!strcmp(key, "smarttube_thumbs")) c.thumbs = atoi(val) != 0;
		else if (!strcmp(key, "media_apps")) snprintf(c.media_apps, sizeof(c.media_apps), "%s", val);
	}
}

// title in a comma list of title ids (spaces allowed), case-sensitive like the ids themselves.
inline bool in_list(const char* title, const char* list) {
	const size_t tl = strlen(title);
	if (tl == 0) return false;
	for (const char* p = list; *p;) {
		while (*p == ',' || *p == ' ') p++;
		const char* e = p;
		while (*e && *e != ',' && *e != ' ') e++;
		if (static_cast<size_t>(e - p) == tl && !strncmp(p, title, tl)) return true;
		p = e;
	}
	return false;
}

// The app in front (or suspended behind Home) is a game: anything that is not a video app or a system app.
// Unknown homebrew counts as a game on purpose: never turning the PS5 off with unsaved progress matters more.
inline bool is_game(const char* title, const char* media_apps) {
	if (title == nullptr || !title[0]) return false;
	if (!strncmp(title, "NPXS", 4)) return false;
	return !in_list(title, media_apps);
}

struct PowerStep {
	int  warn_left = 0;  // > 0: show "Turning off in N s"
	bool off_now   = false;
};

// shown_for: seconds the standby screen has been up (-1 = not shown). Turning off needs: a limit set, no game,
// not paused by the user, and a live module (its status is how we know the screen is really up).
inline PowerStep power_step(long shown_for, const Config& c, bool game, bool paused, bool module_live) {
	PowerStep s;
	if (shown_for < 0 || c.power_off <= 0 || game || paused || !module_live) return s;
	const long left = c.power_off - shown_for;
	if (left <= 0) s.off_now = true;
	else if (left <= c.warn) s.warn_left = static_cast<int>(left);
	return s;
}

// ---- homebrew video players (from the video-watch payload) ------------------------------------------
constexpr int kMinFrames = 5;

// SmartTube (paren=1): "texture upload (...) ... (N in the last" ; Stremio (paren=0): "plane_transfer {frames=N" ;
// YTMS (paren=2): any copy of the tag. Playback = N >= kMinFrames.
inline bool chunk_shows_playback(const char* buf, const char* tag, int paren) {
	const size_t tl = strlen(tag);
	for (const char* p = strstr(buf, tag); p; p = strstr(p + 1, tag)) {
		if (paren == 2) return true;
		const char* q = paren ? strchr(p + tl, '(') : p + tl - 1;
		if (q && atoi(q + 1) >= kMinFrames) return true;
	}
	return false;
}

// Part of buf after the last copy of the previous read's tail; nullptr = nothing new; buf = tail gone, all new.
// (SmartTube rewrites its full log in place, so new text is found by content, not by size.)
inline const char* new_part(const char* buf, size_t n, const char* tail, size_t tail_len) {
	if (!tail_len || n < tail_len) return buf;
	for (size_t i = n - tail_len + 1; i-- > 0;)
		if (!memcmp(buf + i, tail, tail_len)) return i + tail_len == n ? nullptr : buf + i + tail_len;
	return buf;
}

}  // namespace standby
