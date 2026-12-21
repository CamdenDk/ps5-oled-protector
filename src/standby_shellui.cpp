/*
 * standby_shellui.cpp - the part of PS5 OLED Protector that runs inside SceShellUI (injected by standby_daemon.cpp).
 *
 * ShellUI is the only place that can both read the controller over any game (a payload process is refused:
 * scePadOpen 0x809b0081) and draw above every app. This module:
 *   - reads the pad on its own handle (scePadRead, 16 samples every ~0.1 s; sticks count past a dead zone)
 *   - shows the standby screen (black, with a clock and date that glide to a new spot every 10 s) on the
 *     SystemOverlay layer once there has been no input for the time the payload sends (it also sends "hold"
 *     while a video plays, which counts as activity)
 *   - removes it on any input, and tells the payload what it is doing once a second
 * All decisions about video, games and power-off are made in the payload; this file only draws and reads input.
 *
 * Runs on ShellUI's UI thread through a detour of Sce.PlayStation.PUI.Application.Update (once per frame).
 * Other tools (ZhiThemes, OnionHEN, LiveShell) hook the same method: if one is already there we chain after it,
 * the way LiveShell does (GPL-3.0, ZiZc3/LiveShell).
 *
 * GPL-3.0.
 */
#include "standby.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <initializer_list>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <ps5/kernel.h>

#include <onion/detour.h>

extern "C" {
int       get_module_handle(pid_t pid, const char* module_name);
uintptr_t set_ucred_to_ptrace(void);
uintptr_t set_proc_authid(pid_t pid, uintptr_t new_authid);
int       sceUserServiceGetForegroundUser(int* user);
int       sceUserServiceGetInitialUser(int* user);
int       sceUserServiceGetLoginUserIdList(int* list);
int       scePadInit(void);
int       scePadOpen(int user, int type, int index, const void* params);
int       scePadGetHandle(int user, int type, int index);
int       scePadRead(int handle, void* samples, int count);
}

// libonion_detour reads these as weak externs that the host module must define (left undefined the first
// InstallDetour crashes ShellUI: LiveShell's note).
int (*sceKernelMprotect)(void* addr, size_t len, int prot) = nullptr;
bool has_hv_bypass                                          = false;

namespace {

constexpr const char* kBuild = STANDBY_BUILD;

// ---- log over UDP to the payload ---------------------------------------------------------------
int g_sock = -1;  // bound to kUiPort; also used to send

void send_to_daemon(const char* text, size_t n) {
	if (g_sock < 0) return;
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kDaemonPort);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	(void)sendto(g_sock, text, n, 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
}

void ui_log(const char* fmt, ...) {
	char    line[400] = "L ";
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line + 2, sizeof(line) - 2, fmt, ap);
	va_end(ap);
	send_to_daemon(line, strlen(line));
}

bool open_socket() {
	g_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (g_sock < 0) return false;
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(kUiPort);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
		close(g_sock);
		g_sock = -1;
		return false;
	}
	fcntl(g_sock, F_SETFL, fcntl(g_sock, F_GETFL, 0) | O_NONBLOCK);
	return true;
}

// ---- Mono ----------------------------------------------------------------------------------------
using Obj = void*;
Obj (*mono_get_root_domain)();
Obj (*mono_thread_attach)(Obj domain);
Obj (*mono_domain_assembly_open)(Obj domain, const char* name);
Obj (*mono_assembly_get_image)(Obj assembly);
Obj (*mono_class_from_name)(Obj image, const char* name_space, const char* name);
Obj (*mono_class_get_method_from_name)(Obj klass, const char* name, int param_count);
Obj (*mono_class_get_property_from_name)(Obj klass, const char* name);
Obj (*mono_property_get_get_method)(Obj prop);
Obj (*mono_property_get_set_method)(Obj prop);
Obj (*mono_runtime_invoke)(Obj method, Obj obj, void** params, Obj* exc);
Obj (*mono_object_new)(Obj domain, Obj klass);
void (*mono_runtime_object_init)(Obj obj);
Obj (*mono_string_new)(Obj domain, const char* text);
void* (*mono_object_unbox)(Obj obj);
void* (*mono_compile_method)(Obj method);
// optional: rest -> power off and its log lines
Obj (*mono_class_get_methods)(Obj klass, void** iter);
const char* (*mono_method_get_name)(Obj method);
Obj (*mono_method_signature)(Obj method);
uint32_t (*mono_signature_get_param_count)(Obj sig);
Obj (*mono_class_get_field_from_name)(Obj klass, const char* name);
Obj (*mono_class_vtable)(Obj domain, Obj klass);
void (*mono_field_static_get_value)(Obj vtable, Obj field, void* value);

Obj g_domain = nullptr;
Obj g_pui    = nullptr;  // Sce.PlayStation.PUI.dll
Obj g_appsys = nullptr;  // Sce.Vsh.ShellUI.AppSystem.dll

template <typename T>
bool resolve(int handle, T& fn, const char* name) {
	fn = reinterpret_cast<T>(kernel_dynlib_dlsym(-1, static_cast<uint32_t>(handle), name));
	if (fn == nullptr) ui_log("missing symbol %s", name);
	return fn != nullptr;
}
#define RESOLVE(f) ok &= resolve(lib, f, #f)

bool resolve_all() {
	int  lib = get_module_handle(getpid(), "libkernel_sys.sprx");
	bool ok  = lib > 0;
	if (ok) RESOLVE(sceKernelMprotect);
	lib = get_module_handle(getpid(), "libmonosgen-2.0.sprx");
	ok &= lib > 0;
	if (lib > 0) {
		RESOLVE(mono_get_root_domain);
		RESOLVE(mono_thread_attach);
		RESOLVE(mono_domain_assembly_open);
		RESOLVE(mono_assembly_get_image);
		RESOLVE(mono_class_from_name);
		RESOLVE(mono_class_get_method_from_name);
		RESOLVE(mono_class_get_property_from_name);
		RESOLVE(mono_property_get_get_method);
		RESOLVE(mono_property_get_set_method);
		RESOLVE(mono_runtime_invoke);
		RESOLVE(mono_object_new);
		RESOLVE(mono_runtime_object_init);
		RESOLVE(mono_string_new);
		RESOLVE(mono_object_unbox);
		RESOLVE(mono_compile_method);
		bool optional = true;  // missing ones only turn off the PowerManager log/watch
		(void)(optional &= resolve(lib, mono_class_get_methods, "mono_class_get_methods"));
		(void)(optional &= resolve(lib, mono_method_get_name, "mono_method_get_name"));
		(void)(optional &= resolve(lib, mono_method_signature, "mono_method_signature"));
		(void)(optional &= resolve(lib, mono_signature_get_param_count, "mono_signature_get_param_count"));
		(void)(optional &= resolve(lib, mono_class_get_field_from_name, "mono_class_get_field_from_name"));
		(void)(optional &= resolve(lib, mono_class_vtable, "mono_class_vtable"));
		(void)(optional &= resolve(lib, mono_field_static_get_value, "mono_field_static_get_value"));
	}
	return ok;
}
#undef RESOLVE

Obj open_image(const char* path) {
	Obj assembly = mono_domain_assembly_open(g_domain, path);
	return assembly != nullptr ? mono_assembly_get_image(assembly) : nullptr;
}

Obj ui2(const char* name) { return mono_class_from_name(g_pui, "Sce.PlayStation.PUI.UI2", name); }

void* method_thunk(Obj klass, const char* name, int argc) {
	Obj m = klass != nullptr ? mono_class_get_method_from_name(klass, name, argc) : nullptr;
	return m != nullptr ? mono_compile_method(m) : nullptr;
}

void* setter_thunk(Obj klass, const char* name, Obj* method = nullptr) {
	Obj prop = klass != nullptr ? mono_class_get_property_from_name(klass, name) : nullptr;
	Obj set  = prop != nullptr ? mono_property_get_set_method(prop) : nullptr;
	if (method != nullptr) *method = set;
	return set != nullptr ? mono_compile_method(set) : nullptr;
}

template <typename R>
R prop_get(Obj klass, Obj inst, const char* name) {
	Obj prop = klass != nullptr ? mono_class_get_property_from_name(klass, name) : nullptr;
	Obj get  = prop != nullptr ? mono_property_get_get_method(prop) : nullptr;
	void* t  = get != nullptr ? mono_compile_method(get) : nullptr;
	if (t == nullptr || inst == nullptr) return R {};
	return reinterpret_cast<R (*)(Obj)>(t)(inst);
}

// Same calling style as ZhiThemes' Set_Property: the compiled setter called directly.
template <typename P>
void prop_set(Obj klass, Obj inst, const char* name, P value) {
	void* t = inst != nullptr ? setter_thunk(klass, name) : nullptr;
	if (t != nullptr) reinterpret_cast<void (*)(Obj, P)>(t)(inst, value);
}

// Value-type arguments (UIColor, UIFont) go through mono_runtime_invoke with a pointer to the unboxed value.
void prop_set_struct(Obj klass, Obj inst, const char* name, void* unboxed) {
	Obj set = nullptr;
	(void)setter_thunk(klass, name, &set);
	if (set == nullptr || inst == nullptr) return;
	void* args[1] = {unboxed};
	Obj   exc     = nullptr;
	mono_runtime_invoke(set, inst, args, &exc);
}

Obj str(const char* text) { return mono_string_new(g_domain, text); }

void* new_color(float r, float g, float b, float a) {
	Obj   klass = mono_class_from_name(g_pui, "Sce.PlayStation.PUI", "UIColor");
	Obj   boxed = klass != nullptr ? mono_object_new(g_domain, klass) : nullptr;
	void* raw   = boxed != nullptr ? mono_object_unbox(boxed) : nullptr;
	void* ctor  = method_thunk(klass, ".ctor", 4);
	if (raw == nullptr || ctor == nullptr) return nullptr;
	reinterpret_cast<void (*)(void*, float, float, float, float)>(ctor)(raw, r, g, b, a);
	return raw;
}

void* new_font(int size, int style, int weight) {
	Obj   klass = ui2("UIFont");
	Obj   boxed = klass != nullptr ? mono_object_new(g_domain, klass) : nullptr;
	void* raw   = boxed != nullptr ? mono_object_unbox(boxed) : nullptr;
	void* ctor  = method_thunk(klass, ".ctor", 3);
	if (raw == nullptr || ctor == nullptr) return nullptr;
	reinterpret_cast<void (*)(void*, int, int, int)>(ctor)(raw, size, style, weight);
	return raw;
}

Obj find(Obj root, const char* name) {
	void* t = root != nullptr ? method_thunk(ui2("Widget"), "FindWidgetByName", 1) : nullptr;
	return t != nullptr ? reinterpret_cast<Obj (*)(Obj, Obj)>(t)(root, str(name)) : nullptr;
}

void append(Obj parent, Obj child) {
	Obj m = mono_class_get_method_from_name(ui2("Widget"), "AppendChild", 1);
	if (m == nullptr || parent == nullptr || child == nullptr) return;
	void* args[1] = {child};
	Obj   exc     = nullptr;
	mono_runtime_invoke(m, parent, args, &exc);
}

void remove_widget(Obj w) {
	void* t = w != nullptr ? method_thunk(ui2("Widget"), "RemoveFromParent", 0) : nullptr;
	if (t != nullptr) reinterpret_cast<void (*)(Obj)>(t)(w);
}

// ---- the overlay layer -------------------------------------------------------------------------
// "SystemOverlay" sits above Home and every app; "Game" (apps only) is the fallback.
Obj overlay_root() {
	static Obj scene = nullptr;
	if (scene == nullptr) {
		Obj layers = mono_class_from_name(g_appsys, "Sce.Vsh.ShellUI.AppSystem", "LayerManager");
		Obj find_scene = layers != nullptr ? mono_class_get_method_from_name(layers, "FindContainerSceneByPath", 1) : nullptr;
		if (find_scene == nullptr) return nullptr;
		for (const char* path : {"SystemOverlay", "Game"}) {
			void* args[1] = {str(path)};
			Obj   exc     = nullptr;
			Obj   found   = mono_runtime_invoke(find_scene, nullptr, args, &exc);
			if (found != nullptr && exc == nullptr) {
				ui_log("drawing on the %s layer", path);
				scene = found;
				break;
			}
		}
		if (scene == nullptr) return nullptr;
	}
	return prop_get<Obj>(ui2("Scene"), scene, "RootWidget");
}

// ---- standby screen ----------------------------------------------------------------------------
constexpr const char* kPanel  = "id_standby_panel";
constexpr const char* kCell   = "id_standby_cell";
constexpr const char* kClock  = "id_standby_clock";
constexpr const char* kDate   = "id_standby_date";
constexpr const char* kWarn   = "id_standby_warn";
constexpr const char* kFill   = "id_standby_fill";
constexpr const char* kEdges[4] = {"id_standby_edge_t", "id_standby_edge_b", "id_standby_edge_l", "id_standby_edge_r"};
constexpr float kCellW = 1000.0f, kTimeH = 200.0f, kDateH = 70.0f, kWarnH = 60.0f;
constexpr float kCellH = kTimeH + kDateH + kWarnH;
constexpr float kGrey = 0.55f;
constexpr float kEdgeInset = 0.08f;  // the picture "zooms out": black bars close in to 8% per side
constexpr int   kIntroFrames = 66, kOutroFrames = 48, kGlideFrames = 72;
constexpr time_t kMoveSeconds = 10;

bool     g_shown = false;
time_t   g_shown_since = 0;
int      g_intro = kIntroFrames, g_outro = -1, g_glide = kGlideFrames;
float    g_from_x = 0, g_from_y = 0, g_to_x = 0, g_to_y = 0;
time_t   g_next_move = 0;
char     g_time_text[16] = "", g_date_text[48] = "", g_warn_text[96] = "";
uint32_t g_rand = 0x9E3779B9u;

uint32_t next_rand() {
	g_rand ^= g_rand << 13;
	g_rand ^= g_rand >> 17;
	g_rand ^= g_rand << 5;
	return g_rand;
}

float ease(float t) {
	t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
	return t * t * (3.0f - 2.0f * t);
}

void clock_text(char* out, size_t n) {
	const time_t now = time(nullptr);
	tm local {};
	localtime_r(&now, &local);
	snprintf(out, n, "%02d:%02d", local.tm_hour, local.tm_min);
}

const char* ordinal(int d) {
	return (d % 100 >= 11 && d % 100 <= 13) ? "th" : d % 10 == 1 ? "st" : d % 10 == 2 ? "nd" : d % 10 == 3 ? "rd" : "th";
}

void date_text(char* out, size_t n) {  // "Friday 4th December 2026": own tables, ShellUI's libc has no locale
	static const char* days[]   = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
	static const char* months[] = {"January", "February", "March", "April", "May", "June", "July",
	                               "August", "September", "October", "November", "December"};
	const time_t now = time(nullptr);
	tm local {};
	localtime_r(&now, &local);
	snprintf(out, n, "%s %d%s %s %d", days[local.tm_wday], local.tm_mday, ordinal(local.tm_mday), months[local.tm_mon],
	         local.tm_year + 1900);
}

float root_w(Obj root) { return prop_get<float>(ui2("Widget"), root, "Width"); }
float root_h(Obj root) { return prop_get<float>(ui2("Widget"), root, "Height"); }

void random_spot(Obj root, float* x, float* y) {
	const float w = root_w(root), h = root_h(root);
	*x = w > kCellW ? static_cast<float>(next_rand() % static_cast<uint32_t>(w - kCellW)) : 0.0f;
	*y = h > kCellH ? static_cast<float>(next_rand() % static_cast<uint32_t>(h - kCellH)) : 0.0f;
}

void set_rect(Obj w, float x, float y, float width, float height) {
	Obj panel = ui2("Panel");
	prop_set(panel, w, "X", x);
	prop_set(panel, w, "Y", y);
	prop_set(panel, w, "Width", width);
	prop_set(panel, w, "Height", height);
}

Obj new_panel(const char* name, float x, float y, float w, float h) {
	Obj klass = ui2("Panel");
	Obj panel = klass != nullptr ? mono_object_new(g_domain, klass) : nullptr;
	if (panel == nullptr) return nullptr;
	mono_runtime_object_init(panel);
	prop_set(klass, panel, "Name", str(name));
	set_rect(panel, x, y, w, h);
	return panel;
}

void black_fill(Obj panel) {
	if (void* black = new_color(0.0f, 0.0f, 0.0f, 1.0f)) prop_set_struct(ui2("Panel"), panel, "BackgroundColor", black);
	prop_set(ui2("Panel"), panel, "BackgroundVisibility", true);
	prop_set(ui2("Panel"), panel, "BackgroundStyle", 1);
}

// One centred line of grey text in its own row panel (labels inside a Panel ignore margins).
void add_text_row(Obj cell, const char* name, float y, float h, int size, const char* text) {
	Obj   row   = new_panel("", 0.0f, y, kCellW, h);
	void* font  = row != nullptr ? new_font(size, 0, 300) : nullptr;
	Obj   klass = ui2("Label");
	Obj   label = font != nullptr && klass != nullptr ? mono_object_new(g_domain, klass) : nullptr;
	if (label == nullptr) return;
	mono_runtime_object_init(label);
	prop_set(ui2("Panel"), row, "BackgroundVisibility", false);
	prop_set(klass, label, "Name", str(name));
	prop_set(klass, label, "PositionType", 0);
	prop_set(klass, label, "Text", str(text));
	prop_set_struct(klass, label, "Font", font);
	prop_set(klass, label, "HorizontalAlignment", 1);
	prop_set(klass, label, "VerticalAlignment", 1);
	if (void* grey = new_color(kGrey, kGrey, kGrey, 1.0f)) prop_set_struct(klass, label, "TextColor", grey);
	prop_set(klass, label, "Width", kCellW);
	prop_set(klass, label, "Height", h);
	prop_set(klass, label, "FitWidthToText", false);
	prop_set(klass, label, "FitHeightToText", false);
	prop_set(klass, label, "NumberOfLines", 1);
	prop_set(klass, label, "EnableThemedTextShadow", false);
	append(row, label);
	append(cell, row);
}

void set_label(Obj cell, const char* name, const char* text) {
	if (Obj label = find(cell, name)) prop_set(ui2("Label"), label, "Text", str(text));
}

// One frame of the transition: edges inset (0..1), black fill opacity, clock opacity.
void transition(Obj root, Obj panel, Obj cell, float edges, float fill, float clock) {
	const float w = root_w(root), h = root_h(root);
	const float dx = w * kEdgeInset * edges, dy = h * kEdgeInset * edges;
	const float rects[4][4] = {{0, 0, w, dy}, {0, h - dy, w, dy}, {0, 0, dx, h}, {w - dx, 0, dx, h}};
	for (int i = 0; i < 4; i++)
		if (Obj edge = find(panel, kEdges[i])) set_rect(edge, rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
	if (Obj f = find(panel, kFill)) prop_set(ui2("Panel"), f, "Opacity", fill);
	prop_set(ui2("Panel"), cell, "Opacity", clock);
}

void remove_panel(Obj root) {
	if (Obj panel = find(root, kPanel)) remove_widget(panel);
}

void show(Obj root) {
	remove_panel(root);
	const float w = root_w(root), h = root_h(root);
	Obj panel = new_panel(kPanel, 0.0f, 0.0f, w, h);
	if (panel == nullptr) return;
	prop_set(ui2("Panel"), panel, "BackgroundVisibility", false);
	for (const char* edge_name : kEdges)
		if (Obj edge = new_panel(edge_name, 0.0f, 0.0f, 0.0f, 0.0f)) {
			black_fill(edge);
			append(panel, edge);
		}
	if (Obj fill = new_panel(kFill, 0.0f, 0.0f, w, h)) {
		black_fill(fill);
		prop_set(ui2("Panel"), fill, "Opacity", 0.0f);
		append(panel, fill);
	}
	float x = 0, y = 0;
	random_spot(root, &x, &y);
	if (Obj cell = new_panel(kCell, x, y, kCellW, kCellH)) {
		prop_set(ui2("Panel"), cell, "BackgroundVisibility", false);
		prop_set(ui2("Panel"), cell, "Opacity", 0.0f);
		clock_text(g_time_text, sizeof(g_time_text));
		date_text(g_date_text, sizeof(g_date_text));
		add_text_row(cell, kClock, 0.0f, kTimeH, 140, g_time_text);
		add_text_row(cell, kDate, kTimeH, kDateH, 44, g_date_text);
		add_text_row(cell, kWarn, kTimeH + kDateH, kWarnH, 34, g_warn_text);
		append(panel, cell);
	}
	append(root, panel);
	g_from_x = g_to_x = x;
	g_from_y = g_to_y = y;
	g_glide     = kGlideFrames;
	g_next_move = time(nullptr) + kMoveSeconds;
	g_intro     = 0;
	g_outro     = -1;
	g_shown     = true;
	g_shown_since = time(nullptr);
	ui_log("standby on");
}

void hide(Obj root) {
	remove_panel(root);
	g_shown = false;
	g_outro = -1;
	ui_log("standby off");
}

// Every frame while shown: intro/outro, glide, clock text.
void animate(Obj root) {
	Obj panel = find(root, kPanel);
	if (panel == nullptr) {  // something cleared the layer: draw it again
		show(root);
		return;
	}
	Obj cell = find(panel, kCell);
	if (cell == nullptr) return;
	if (g_outro >= 0) {
		g_outro++;
		const float t = static_cast<float>(g_outro) / kOutroFrames;
		transition(root, panel, cell, 1.0f - ease((t - 0.4f) / 0.6f), 1.0f - ease((t - 0.15f) / 0.65f), 1.0f - ease(t / 0.3f));
		if (g_outro >= kOutroFrames) hide(root);
		return;
	}
	if (g_intro < kIntroFrames) {
		g_intro++;
		const float t = static_cast<float>(g_intro) / kIntroFrames;
		transition(root, panel, cell, ease(t / 0.6f), ease((t - 0.2f) / 0.65f), ease((t - 0.75f) / 0.25f));
	}
	const time_t now = time(nullptr);
	if (g_glide >= kGlideFrames && now >= g_next_move) {
		g_from_x = g_to_x;
		g_from_y = g_to_y;
		random_spot(root, &g_to_x, &g_to_y);
		g_glide     = 0;
		g_next_move = now + kMoveSeconds;
	}
	if (g_glide < kGlideFrames) {
		g_glide++;
		const float e = ease(static_cast<float>(g_glide) / kGlideFrames);
		prop_set(ui2("Panel"), cell, "X", g_from_x + (g_to_x - g_from_x) * e);
		prop_set(ui2("Panel"), cell, "Y", g_from_y + (g_to_y - g_from_y) * e);
	}
	char text[16];
	clock_text(text, sizeof(text));
	if (strcmp(text, g_time_text) != 0) {
		snprintf(g_time_text, sizeof(g_time_text), "%s", text);
		set_label(cell, kClock, g_time_text);
		char date[sizeof(g_date_text)];
		date_text(date, sizeof(date));
		if (strcmp(date, g_date_text) != 0) {
			snprintf(g_date_text, sizeof(g_date_text), "%s", date);
			set_label(cell, kDate, g_date_text);
		}
	}
}

// ---- controller ----------------------------------------------------------------------------------
struct PadSample {  // scePadRead sample, 120 bytes
	uint32_t buttons;
	uint8_t  lx, ly, rx, ry, l2, r2;
	uint8_t  rest[110];
};
constexpr int kDeadZone = 40;
int    g_pad = -1;
time_t g_pad_retry = 0;
bool   g_blind = true;  // no pad handle: input can't be seen, so the screen is never shown (it could not be dismissed)

bool stick_moved(uint8_t v) { return v > 128 + kDeadZone || v + kDeadZone < 128; }

int pick_user() {
	int user = -1;
	if (sceUserServiceGetForegroundUser(&user) == 0 && user != -1 && user != 0) return user;
	user = -1;  // after a rest cycle the foreground user can stay -1
	if (sceUserServiceGetInitialUser(&user) == 0 && user != -1 && user != 0) return user;
	int list[16];
	for (int& u : list) u = -1;
	if (sceUserServiceGetLoginUserIdList(list) == 0)
		for (int u : list)
			if (u != -1 && u != 0) return u;
	return -1;
}

bool pad_activity(time_t now) {
	if (g_pad < 0) {
		if (now < g_pad_retry) return true;  // blind counts as active
		g_pad_retry = now + 5;
		g_blind     = true;
		const int user = pick_user();
		if (user == -1) return true;
		scePadInit();
		g_pad = scePadOpen(user, 0, 0, nullptr);
		if (g_pad == static_cast<int>(0x80920004)) g_pad = scePadGetHandle(user, 0, 0);  // already open in ShellUI
		ui_log("pad open user=%d rc=0x%x", user, g_pad);
		if (g_pad < 0) return true;
		g_blind = false;
	}
	static PadSample samples[16];
	const int n = scePadRead(g_pad, samples, 16);
	if (n < 0) {
		ui_log("pad read rc=0x%x, reopening", n);
		g_pad = -1;
		return false;
	}
	for (int i = 0; i < n; i++) {
		const PadSample& p = samples[i];
		if (p.buttons || p.l2 > kDeadZone || p.r2 > kDeadZone || stick_moved(p.lx) || stick_moved(p.ly) ||
		    stick_moved(p.rx) || stick_moved(p.ry))
			return true;
	}
	return false;
}

// ---- state from the payload -------------------------------------------------------------------------
struct Command {
	int    idle = 60;
	bool   hold = false, off = false, game = false, force = false;  // force = test mode: show now
	int    warn = 0;
	bool   rest_to_off = true;
	time_t at   = 0;  // when it arrived; older than 10 s = the payload is gone, defaults apply
};
Command g_cmd;
bool    g_retired = false;
bool    g_force_dismissed = false;  // input during a test ends it
time_t  g_active  = 0;  // last input or video

void request_turn_off(const char* why);
void setup_power(Obj appsys);

void read_commands(time_t now) {
	char buf[256];
	for (;;) {
		const ssize_t n = recv(g_sock, buf, sizeof(buf) - 1, 0);
		if (n <= 0) break;
		buf[n] = 0;
		if (buf[0] == 'C') {
			int idle = 60, hold = 0, off = 0, warn = 0, game = 0, force = 0, rest_off = 1;
			if (sscanf(buf + 1, "%d %d %d %d %d %d %d", &idle, &hold, &off, &warn, &game, &force, &rest_off) >= 4) {
				g_cmd.rest_to_off = rest_off != 0;
				g_cmd.idle = idle >= 10 ? idle : 10;
				g_cmd.hold = hold != 0;
				g_cmd.off  = off != 0;
				g_cmd.warn = warn;
				g_cmd.game = game != 0;
				g_cmd.force = force != 0;
				g_cmd.at   = now;
			}
		} else if (buf[0] == 'R') {
			g_retired = true;
		} else if (buf[0] == 'O') {
			request_turn_off("the payload asked");
		}
	}
	if (g_cmd.at != 0 && now - g_cmd.at > 10) {  // payload gone: plain input timer, nothing held
		g_cmd = Command {};
	}
}

void send_status(time_t last_input) {
	char line[160];
	const int n = snprintf(line, sizeof(line), "S %d %ld %ld %d %s", g_shown ? 1 : 0, static_cast<long>(g_shown ? g_shown_since : 0),
	                       static_cast<long>(last_input), g_blind ? 0 : 1, kBuild);
	send_to_daemon(line, static_cast<size_t>(n));
}

int    g_frames = 0;
time_t g_last_input = 0, g_last_status = 0;

// ---- rest -> power off, inside ShellUI ---------------------------------------------------------------
// The system power flag only reads "rest" once the PS5 is already asleep, and a power-off request is ignored
// then (seen on 13.60). ShellUI's PowerManager is where rest is asked for (ZhiThemes' Rest Mode button calls
// RequestShutdown(object reason, int appId)), so the module catches it there, asks the payload to turn the PS5
// off while it is still awake, and drops the rest request. If the payload isn't running, rest goes ahead.
// Turning off: sceSystemServiceRequestPowerOff from the payload returns 0 and does nothing (13.60), so the module
// asks ShellUI's PowerManager, the way ZhiThemes' Turn Off button does: RequestStateChange(3, reason null, boot 0,
// user -1, app -1), run on the UI thread ~0.4 s after the request (a menu that asked closes first).
Obj    g_pm_vtable = nullptr, g_pm_state = nullptr;  // PowerManager.<CurrentState>k__BackingField (static)
Obj    g_pm_state_change = nullptr;                  // PowerManager.RequestStateChange/5
time_t g_off_asked = 0;
int    g_off_pending = 0;  // frames until the turn-off runs; 0 = none

bool payload_live(time_t now) { return !g_retired && g_sock >= 0 && g_cmd.at != 0 && now - g_cmd.at <= 10; }

void request_turn_off(const char* why) {
	if (g_off_pending == 0) g_off_pending = 24;
	ui_log("turn off requested: %s", why);
}

void run_turn_off() {
	bool ok = false;
	if (g_pm_state_change != nullptr) {
		int32_t state = 3, boot = 0, user = -1, app = -1;
		void*   args[5] = {&state, nullptr, &boot, &user, &app};
		Obj     exc     = nullptr;
		Obj     ret     = mono_runtime_invoke(g_pm_state_change, nullptr, args, &exc);
		ok              = ret != nullptr && exc == nullptr && *static_cast<bool*>(mono_object_unbox(ret));
		ui_log("PowerManager.RequestStateChange(3) -> %s%s", ok ? "true" : "false", exc != nullptr ? " (exception)" : "");
	} else {
		ui_log("PowerManager.RequestStateChange not found");
	}
	if (!ok) send_to_daemon("P", 1);  // the payload's own way, as a last try
}

bool ask_power_off(time_t now, const char* why) {
	if (!g_cmd.rest_to_off || !payload_live(now)) return false;
	if (now - g_off_asked >= 20) {
		g_off_asked = now;
		ui_log("%s: turning the PS5 off instead of rest", why);
		request_turn_off("rest mode was requested");
	}
	return true;
}

using ShutdownFn = bool (*)(Obj reason, int app_id);
ShutdownFn g_shutdown_orig = nullptr;

bool RequestShutdown_Hook(Obj reason, int app_id) {
	if (ask_power_off(time(nullptr), "rest mode requested (PowerManager.RequestShutdown)")) return true;
	ui_log("rest mode requested: let through (%s)", g_cmd.rest_to_off ? "payload not running" : "rest_to_off=0");
	return g_shutdown_orig(reason, app_id);
}

// Any other way into rest (timer, HDMI-CEC) still changes PowerManager's state: 1 restarting, 2/3 off or rest
// (names and values disagree between builds; a power-off request while turning off anyway is harmless).
void watch_power_state(time_t now) {
	static int32_t last = 0;
	if (g_pm_vtable == nullptr || g_pm_state == nullptr) return;
	int32_t v = 0;
	mono_field_static_get_value(g_pm_vtable, g_pm_state, &v);
	if (v == last) return;
	ui_log("ShellUI power state %d -> %d", last, v);
	last = v;
	if (v == 2 || v == 3) (void)ask_power_off(now, "ShellUI power state changed");
}

void tick() {
	Obj root = nullptr;
	static bool cleaned = false;
	if (!cleaned && (root = overlay_root()) != nullptr) {  // a panel left by an earlier module of ours
		cleaned = true;
		if (find(root, kPanel) != nullptr) {
			remove_panel(root);
			ui_log("removed a panel left by an earlier module");
		}
	}
	if (g_shown && (root != nullptr || (root = overlay_root()) != nullptr)) animate(root);
	if (g_off_pending > 0 && --g_off_pending == 0) run_turn_off();
	if (++g_frames < 6) return;  // input and state every ~0.1 s
	g_frames = 0;
	const time_t now = time(nullptr);
	if (g_rand == 0x9E3779B9u) g_rand ^= static_cast<uint32_t>(now);
	if (g_active == 0) g_active = now;
	static time_t power_at = 0;  // rest -> off setup: on this (UI) thread, 20 s after the first tick
	if (power_at == 0) power_at = now + 20;
	if (power_at > 0 && now >= power_at) {
		power_at = -1;
		setup_power(g_appsys);
	}
	read_commands(now);
	watch_power_state(now);
	if (pad_activity(now)) {
		g_active = now;
		if (!g_blind) {
			g_last_input = now;
			if (g_cmd.force) g_force_dismissed = true;
		}
	}
	if (!g_cmd.force) g_force_dismissed = false;
	if (g_cmd.hold) g_active = now;
	if (now != g_last_status) {
		g_last_status = now;
		send_status(g_last_input);
	}
	// Power-off countdown text under the date (the payload sends the seconds left).
	char warn[sizeof(g_warn_text)] = "";
	if (g_cmd.warn > 0) snprintf(warn, sizeof(warn), "Turning off in %d s - press any button to cancel", g_cmd.warn);
	if (strcmp(warn, g_warn_text) != 0) {
		snprintf(g_warn_text, sizeof(g_warn_text), "%s", warn);
		if (g_shown && (root != nullptr || (root = overlay_root()) != nullptr))
			if (Obj panel = find(root, kPanel))
				if (Obj cell = find(panel, kCell)) set_label(cell, kWarn, g_warn_text);
	}
	const bool test = g_cmd.force && !g_force_dismissed;
	const bool want = !g_retired && (test || (!g_cmd.off && !g_blind && now - g_active >= g_cmd.idle));
	if (want == g_shown || (!want && g_outro >= 0)) return;
	if (root == nullptr && (root = overlay_root()) == nullptr) return;
	if (want)
		show(root);
	else if (g_retired)
		hide(root);  // at once: the newer module takes over
	else
		g_outro = 0;  // animate out; animate() removes the panel at the end
}

// ---- Application.Update detour -------------------------------------------------------------------
using UpdateFn = void (*)(Obj self);
UpdateFn g_update_orig = nullptr;
bool     g_gone        = false;  // retired and cleaned up: pass straight through

void Update_Hook(Obj self) {
	if (!g_gone) {
		tick();
		if (g_retired && !g_shown) {
			g_gone = true;
			ui_log("retired: a newer PS5 OLED Protector module takes over");
			if (g_sock >= 0) {
				close(g_sock);
				g_sock = -1;
			}
		}
	}
	g_update_orig(self);
}

// Where a hook's jump at the start of a method goes; 0 = the method does not start with a hook jump.
uint64_t jump_target(uint64_t at) {
	const uint8_t* c = reinterpret_cast<const uint8_t*>(at);
	uint64_t       t = 0;
	if (c[0] == 0xe9) {
		int32_t rel = 0;
		memcpy(&rel, c + 1, 4);
		t = at + 5 + static_cast<int64_t>(rel);
	} else if (c[0] == 0xff && c[1] == 0x25 && c[2] == 0 && c[3] == 0 && c[4] == 0 && c[5] == 0) {
		memcpy(&t, c + 6, 8);
	} else if (c[0] == 0x48 && c[1] == 0xb8 && c[10] == 0xff && c[11] == 0xe0) {
		memcpy(&t, c + 2, 8);
	}
	return t;
}

// Hook a compiled method; if another tool (or an older module of ours) already did, chain in front of it
// (logic from LiveShell, GPL-3.0). *orig gets what the hook must call to run the method as before.
// A method that already starts with a hook jump is NEVER detoured over: InstallDetour can "succeed" there and
// copy the other hook's jump into its trampoline without the address after it, and ShellUI crashes seconds
// later (seen 2026-12-20 when a newer module of ours went in over an older one, and when ZhiThemes hooked
// after us on a fresh boot).
// JIT code on the PS5 is execute-only: reading or writing it before it is made readable crashes ShellUI
// (2026-12-21 14:15: mprotect of a 32 KiB span around RequestShutdown failed, the byte read after it killed
// ShellUI). MakeCodeReadable covers only the pages needed and falls back to a kernel mprotect.
bool readable(uint64_t addr, const char* what) {
	if (addr != 0 && MakeCodeReadable(addr, 32)) return true;
	ui_log("%s: code at %#lx could not be made readable: not touching it", what, static_cast<unsigned long>(addr));
	return false;
}

bool hook_method(uint64_t addr, void* hook, void** orig, const char* what) {
	*orig = nullptr;
	if (!readable(addr, what)) return false;
	const uint8_t* s0 = reinterpret_cast<const uint8_t*>(addr);
	ui_log("%s: readable, starts %02x %02x %02x %02x %02x %02x", what, s0[0], s0[1], s0[2], s0[3], s0[4], s0[5]);
	if (jump_target(addr) == 0) {
		ui_log("%s: InstallDetour", what);
		if (InstallDetour(addr, hook, orig) && *orig != nullptr) return true;
		*orig = nullptr;
	}
	const uint8_t* b = reinterpret_cast<const uint8_t*>(addr);
	ui_log("%s already hooked: starts %02x %02x %02x %02x %02x %02x", what, b[0], b[1], b[2], b[3], b[4], b[5]);
	uint64_t next = jump_target(addr);
	// The other hook is "jmp [rip+0] <address>": point that address at us, and call the old one after.
	if (next != 0 && b[0] == 0xff && b[1] == 0x25 && b[2] == 0 && b[3] == 0 && b[4] == 0 && b[5] == 0) {
		*orig               = reinterpret_cast<void*>(next);
		const uint64_t mine = reinterpret_cast<uint64_t>(hook);
		memcpy(reinterpret_cast<void*>(addr + 6), &mine, sizeof(mine));
		uint64_t now = 0;
		memcpy(&now, reinterpret_cast<const void*>(addr + 6), sizeof(now));
		if (now == mine) {
			ui_log("%s: chained in front of the other hook (%#lx)", what, static_cast<unsigned long>(next));
			return true;
		}
		*orig = nullptr;
	}
	for (int depth = 0; next != 0 && depth < 3; ++depth) {
		if (!readable(next, what)) break;
		if (jump_target(next) == 0 && InstallDetour(next, hook, orig) && *orig != nullptr) {
			ui_log("%s: chained after the other hook at %#lx", what, static_cast<unsigned long>(next));
			return true;
		}
		*orig = nullptr;
		next  = jump_target(next);
	}
	ui_log("%s hook FAILED: %s", what, DetourLastError());
	return false;
}

bool hook_update(uint64_t addr) {
	return hook_method(addr, reinterpret_cast<void*>(&Update_Hook), reinterpret_cast<void**>(&g_update_orig), "Update");
}

// ZhiThemes hooks Application.Update too, and must go first: if we are first and it hooks over us, ShellUI
// crashes ~13 s later (fresh boots on 2026-12-20). With ZhiThemes on the console, wait until Update starts with
// its hook and the first bytes have stayed the same for 6 s (it hooks Update twice), then chain in front.
// ZhiThemes not loading (its safe mode) = hook anyway after 90 s.
bool zhithemes_here() {  // its theme web server (4444) runs inside ShellUI; /data is not visible from here
	if (access("/data/ZhiThemes", F_OK) == 0) return true;
	const int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return false;
	sockaddr_in a {};
	a.sin_family      = AF_INET;
	a.sin_port        = htons(4444);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	const bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
	close(s);
	return ok;
}

void wait_for_zhithemes(uint64_t addr) {
	if (!zhithemes_here()) {
		ui_log("ZhiThemes not in this ShellUI: hooking Update now");
		return;
	}
	if (!readable(addr, "Update")) {  // can't look at Update: give ZhiThemes a fixed time instead
		sleep(10);
		return;
	}
	uint8_t last[16];
	memcpy(last, reinterpret_cast<const void*>(addr), sizeof(last));
	int stable = 0;
	for (int i = 0; i < 360; i++) {  // 0.25 s steps, 90 s
		usleep(250 * 1000);
		uint8_t now[16];
		memcpy(now, reinterpret_cast<const void*>(addr), sizeof(now));
		if (memcmp(now, last, sizeof(now)) != 0) {
			memcpy(last, now, sizeof(last));
			stable = 0;
			continue;
		}
		if (jump_target(addr) != 0 && ++stable >= 24) {
			ui_log("Update hooked by ZhiThemes and settled (%.1f s): going in after it", (i + 1) * 0.25);
			return;
		}
	}
	ui_log("ZhiThemes never hooked Update within 90 s: hooking anyway");
}

// PowerManager: log its power methods once (to see the paths on new firmwares), hook RequestShutdown, watch state.
void setup_power(Obj appsys) {
	Obj pm = mono_class_from_name(appsys, "Sce.Vsh.ShellUI.AppSystem", "PowerManager");
	if (pm == nullptr) {
		ui_log("rest -> off: PowerManager not found (the payload's fallback stays)");
		return;
	}
	if (mono_class_get_methods != nullptr && mono_method_get_name != nullptr && mono_method_signature != nullptr &&
	    mono_signature_get_param_count != nullptr) {
		char  line[360] = "PowerManager:";
		void* iter      = nullptr;
		while (Obj m = mono_class_get_methods(pm, &iter)) {
			const char* n = mono_method_get_name(m);
			if (n == nullptr || (!strstr(n, "Request") && !strstr(n, "Shutdown") && !strstr(n, "Standby") && !strstr(n, "Suspend") &&
			                     !strstr(n, "Rest") && !strstr(n, "Off") && !strstr(n, "State")))
				continue;
			Obj  sig = mono_method_signature(m);
			char item[96];
			snprintf(item, sizeof(item), " %s/%u", n, sig != nullptr ? mono_signature_get_param_count(sig) : 99u);
			if (strlen(line) + strlen(item) >= sizeof(line) - 1) {
				ui_log("%s", line);
				snprintf(line, sizeof(line), "PowerManager:");
			}
			strncat(line, item, sizeof(line) - strlen(line) - 1);
		}
		ui_log("%s", line);
	}
	ui_log("power step: state field");  // step logs: find which call crashes ShellUI (2026-12-20 23:29 crash loop)
	if (mono_class_get_field_from_name != nullptr && mono_class_vtable != nullptr && mono_field_static_get_value != nullptr) {
		g_pm_state  = mono_class_get_field_from_name(pm, "<CurrentState>k__BackingField");
		ui_log("power step: vtable");
		g_pm_vtable = g_pm_state != nullptr ? mono_class_vtable(g_domain, pm) : nullptr;
		if (g_pm_vtable == nullptr) ui_log("rest -> off: PowerManager state not readable");
	}
	ui_log("power step: RequestStateChange lookup");
	g_pm_state_change = mono_class_get_method_from_name(pm, "RequestStateChange", 5);
	if (g_pm_state_change == nullptr) ui_log("PowerManager.RequestStateChange/5 not found: turning off uses the payload's way");
	ui_log("power step: compile RequestShutdown");
	Obj   m    = mono_class_get_method_from_name(pm, "RequestShutdown", 2);
	void* addr = m != nullptr ? mono_compile_method(m) : nullptr;
	if (addr != nullptr) ui_log("power step: hook RequestShutdown at %#lx", static_cast<unsigned long>(reinterpret_cast<uint64_t>(addr)));
	if (addr == nullptr) {
		ui_log("rest -> off: PowerManager.RequestShutdown/2 not found");
		return;
	}
	if (hook_method(reinterpret_cast<uint64_t>(addr), reinterpret_cast<void*>(&RequestShutdown_Hook),
	                reinterpret_cast<void**>(&g_shutdown_orig), "RequestShutdown"))
		ui_log("rest -> off: PowerManager.RequestShutdown hooked");
}

}  // namespace

// ---- entry (started by the payload's injector) -------------------------------------------------------
extern "C" int main(int argc, char const* argv[]) {
	(void)argc;
	(void)argv;
	// The injector is still inside ShellUI for a few ms after starting this thread: touch nothing until it is gone.
	usleep(1500 * 1000);
	if (!open_socket()) {
		// Port taken = another module of ours is still active in this ShellUI: never run two.
		for (;;) sleep(60);
	}
	const pid_t     pid        = getpid();
	uintptr_t old_authid = set_ucred_to_ptrace();
	ui_log("module %s starting in ShellUI pid %d", kBuild, static_cast<int>(pid));
	// The authid is ShellUI's own, for the whole process: hold the raised one only for setup, never while waiting
	// (it was held through the 90 s ZhiThemes wait, racing ZhiThemes' own raise/restore of the same value).
	auto drop_authid = [&]() {
		if (old_authid != 0) set_proc_authid(pid, old_authid);
		old_authid = 0;
	};
	auto done = [&](bool ok, const char* why) {
		drop_authid();
		ui_log("%s", why);
		if (!ok && g_sock >= 0) {
			close(g_sock);
			g_sock = -1;
		}
		for (;;) sleep(60);  // never return: the hook code lives in this ELF
	};
	if (!resolve_all()) done(false, "setup failed: symbols missing");
	g_domain = mono_get_root_domain();
	mono_thread_attach(g_domain);
	char probe[64];
	has_hv_bypass = sceKernelMprotect(probe, sizeof(probe), 0x7) == 0;
	g_pui    = open_image("/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
	g_appsys = open_image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
	if (g_pui == nullptr || g_appsys == nullptr) done(false, "setup failed: ShellUI assemblies not found");
	Obj   app    = mono_class_from_name(g_pui, "Sce.PlayStation.PUI", "Application");
	Obj   update = app != nullptr ? mono_class_get_method_from_name(app, "Update", 0) : nullptr;
	void* addr   = update != nullptr ? mono_compile_method(update) : nullptr;
	if (addr == nullptr) done(false, "setup failed: Application.Update not found");
	drop_authid();
	// setup_power (PowerManager class init, RequestShutdown hook) runs later on the UI thread, from tick():
	// done here, on this thread, during ShellUI's start it crashed ShellUI on fresh boots (2026-12-20).
	wait_for_zhithemes(reinterpret_cast<uint64_t>(addr));
	if (!hook_update(reinterpret_cast<uint64_t>(addr))) done(false, "setup failed: could not hook Application.Update");
	done(true, "module ready");
	return 0;
}
