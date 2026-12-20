// Host tests for src/standby_logic.hpp:  c++ -std=c++20 -Wall -I src tests/test_logic.cpp -o /tmp/t && /tmp/t
#include "standby_logic.hpp"

#include <cstdio>

static int fails = 0, passes = 0;
#define CHECK(c)                                                    \
	do {                                                            \
		if (c) passes++;                                            \
		else {                                                      \
			fails++;                                                \
			printf("FAIL line %d: %s\n", __LINE__, #c);             \
		}                                                           \
	} while (0)

using namespace standby;

int main() {
	// config
	Config c;
	CHECK(c.idle == 60 && c.game_idle == 180 && c.power_off == 300 && c.warn == 30 && c.rest_to_off);
	parse_config("# comment\nidle = 90  # x\ngame_idle=5\npower_off=0\nrest_to_off=0\r\nmedia_apps= AAAA00001, BBBB00002\nbogus=1\n", c);
	CHECK(c.idle == 90);
	CHECK(c.game_idle == 10);  // clamped
	CHECK(c.power_off == 0);
	CHECK(!c.rest_to_off);
	CHECK(in_list("BBBB00002", c.media_apps));
	CHECK(!in_list("BBBB0000", c.media_apps));
	Config d;
	parse_config("power_off=20\nwarn=500", d);
	CHECK(d.power_off == 60 && d.warn == 120);

	// games
	const char* media = "PPSA98260,PPSA74126";
	CHECK(!is_game("", media));
	CHECK(!is_game("NPXS40087", media));
	CHECK(!is_game("PPSA98260", media));
	CHECK(is_game("PPSA35399", media));
	CHECK(is_game("FAKE77031", media));

	// power-off steps
	Config p;  // 300 s, warn 30
	CHECK(!power_step(-1, p, false, false, true).off_now);
	CHECK(power_step(100, p, false, false, true).warn_left == 0);
	CHECK(power_step(270, p, false, false, true).warn_left == 30);
	CHECK(power_step(299, p, false, false, true).warn_left == 1);
	CHECK(power_step(300, p, false, false, true).off_now);
	CHECK(!power_step(400, p, true, false, true).off_now);   // game open
	CHECK(!power_step(400, p, false, true, true).off_now);   // paused
	CHECK(!power_step(400, p, false, false, false).off_now); // module gone
	Config never;
	never.power_off = 0;
	CHECK(!power_step(99999, never, false, false, true).off_now);

	// player logs
	CHECK(chunk_shows_playback("ffmpeg: texture upload (1920x1080) took 2 ms (60 in the last 10 seconds)", "texture upload (", 1));
	CHECK(!chunk_shows_playback("ffmpeg: texture upload (1920x1080) took 2 ms (3 in the last 10 seconds)", "texture upload (", 1));
	CHECK(chunk_shows_playback("x plane_transfer {frames=720, avg=1}", "plane_transfer {frames=", 0));
	CHECK(!chunk_shows_playback("x plane_transfer {frames=0, avg=1}", "plane_transfer {frames=", 0));
	CHECK(chunk_shows_playback("[player] opening streams", "[player] opening streams", 2));
	const char* buf = "aaaaBBBBcccc";
	CHECK(new_part(buf, 12, "BBBB", 4) == buf + 8);
	CHECK(new_part(buf, 12, "cccc", 4) == nullptr);
	CHECK(new_part(buf, 12, "zzzz", 4) == buf);
	CHECK(new_part(buf, 12, "", 0) == buf);

	printf("%d passed, %d failed\n", passes, fails);
	return fails ? 1 : 0;
}
