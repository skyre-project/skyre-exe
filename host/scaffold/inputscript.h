// inputscript.h -- scripted keyboard / mouse / gamepad input and console commands for test runs (scaffolding, NOT
// game code; our own code, GPL-3.0-or-later). Shared unchanged by the retail capture proxy (tools/capture/src/
// capture.cpp, config key `input_script`) and the boot host (src/host/boot.cpp, env BOOT_INPUT).
//
// How input gets in. Skyrim reads the keyboard and the mouse through DirectInput 8 and the gamepad through XInput,
// so window messages (PostMessage WM_KEYDOWN) do not reach it. install() points the MAIN module's import slots at
// wrappers:
//   * dinput8!DirectInput8Create -> patch IDirectInput8::CreateDevice (vtable slot 3) of the returned object; for the
//     GUID_SysKeyboard / GUID_SysMouse devices patch Acquire (7), GetDeviceState (9) and GetDeviceData (10) of their
//     vtables (dispatch by `this`, so other devices pass through untouched).
//       keyboard: BSWin32KeyboardDevice::Poll (sub_140e127c0) reads buffered events (GetDeviceData, 10 x 0x18-byte
//                 DIDEVICEOBJECTDATA). The wrapper appends one synthetic event per key whose scripted state differs
//                 from what it last reported (state-based: a held key stays down, the game re-fires it itself).
//       mouse:    BSWin32MouseDevice::Poll (sub_140e13130) reads DIMOUSESTATE2 (GetDeviceState, 0x14 bytes). The
//                 wrapper adds the scripted motion (lX/lY/lZ, consumed once) and ORs the scripted buttons.
//     Once the timeline has started, a failing Acquire / GetDeviceState / GetDeviceData of these two devices (the
//     window is not in the foreground and the device is DISCL_FOREGROUND) is answered DI_OK with only the scripted
//     input, so a background game copy (bAlwaysActive=1) is driven the same as a focused one.
//   * xinput XInputGetState / XInputGetCapabilities (retail imports xinput1_3 by ORDINAL 2 / 4): after the script's
//     first `pad` command, user index 0 reports a connected pad in the scripted state (BSPCGamepadDeviceHandler::Poll
//     retries the pad enumeration every frame while it has no device). The boot host does not import XInputGetState
//     yet (sub_140ea30e0 is a stub), so pad input is retail-only for now.
// Nothing is injected before start(); the integrator calls it at its "main menu is up" point (proxy: the abtest
// readiness = MainMenu::AdvanceMovie ran + abtest_quiet_ms without a new function; host: N main-menu frames, then
// process CPU < 2 cores over 1 s -- the driver's cold shader compile is over -- BOOT_INPUT_SETTLE in boot.cpp).
//
// Script format: one command per line, `#` starts a comment. Each line is `<ms> <command> [args]`, <ms> counted
// from the current ANCHOR: start() at first, then the moment the last `wait_ingame` succeeded. Lines run in file
// order (a time earlier than the previous line's runs immediately).
//   <ms> key <name|0xNN> down|up|tap [hold_ms]   DirectInput scan code; names: A-Z 0-9 F1-F12 ESC ENTER SPACE TAB
//                                                BACKSPACE LSHIFT RSHIFT LCTRL RCTRL LALT RALT UP DOWN LEFT RIGHT
//                                                GRAVE(console) MINUS EQUALS HOME END PGUP PGDN INSERT DELETE ...
//                                                tap = down now, up after hold_ms (default 80)
//   <ms> mouse <dx> <dy> [over_ms]               relative motion (counts), spread over over_ms (default: at once)
//   <ms> mouse_button <0-7> down|up|tap [hold_ms]   0 = left, 1 = right, 2 = middle
//   <ms> wheel <dz>                              wheel counts (120 = one notch)
//   <ms> pad stick l|r <x> <y>                   -32768..32767
//   <ms> pad trigger l|r <0-255>
//   <ms> pad button <A|B|X|Y|LB|RB|START|BACK|LTHUMB|RTHUMB|DUP|DDOWN|DLEFT|DRIGHT> down|up|tap [hold_ms]
//   <ms> pad connect | pad disconnect
//   <ms> console <command text>                  Console::ExecuteCommand (e.g. `console coc XTestGrantInt5`). With an
//                                                integrator that calls main_poll() from the game's message loop and
//                                                sets Env::console_flush, the command is queued AND run on the main
//                                                thread there (Script::CompileAndRun via the console script queue),
//                                                and the script waits (<= 10 s) until it ran. Without that, the
//                                                game ran the queued script later INSIDE the frame's job list: a
//                                                `save` there deadlocks on the renderer lock (retail too), and a
//                                                command saw the selected ref of queue time (prid did nothing)
//   <ms> pos [label]                             log the player's position, yaw and cell (+ the distance and the yaw
//                                                change since the previous `pos`)
//   <ms> wait_ingame [timeout_ms]                wait until, for 2 s without a break, the player is in a cell with
//                                                3D loaded AND no menu pauses the game (UI numPausesGame == 0: the
//                                                Loading Menu has closed; it reads 1 at the main menu); default
//                                                timeout 120000; then the anchor moves to now
//   <ms> log <text>
//   <ms> shot <name>                             screenshot of the next presented frame (scaffold/d3dshot.h):
//                                                <name>[.png] in the integrator's shot folder (proxy: the folder of
//                                                the `shot` path, else the run folder; host: that of BOOT_SHOT, else
//                                                BOOT_SHOT_DIR, else the working directory); an absolute path as given
//   <ms> dump3d <form id hex> [depth] [fp]       log the reference's current 3D (vfunc 0x380 Get3D2): per node its class,
//                                                name, flags; `fp` = the player's first-person 3D (+0x900)
//                                                (+0xF4; bit 0 = hidden/app-culled), world translate / scale, bound
//                                                radius, child count, down to depth (default 4). For "NPC invisible"
//                                                bugs: compare a visible and an invisible actor (2026-11-07)
//   <ms> dumpcc <form id hex>                    log the actor's character controller (process +0xF8 -> middle high
//                                                +0x8 -> +0x250): class, position, the hkpCharacterContext state,
//                                                flags, fall time / heights, support, velocities, and for the rigid
//                                                body controller the body's position / velocity. For "NPCs sink
//                                                into the ground / keep falling" (2026-11-15): ours vs retail
//   <ms> dumprb <form id hex>                    log the reference's Havok rigid bodies: every node of its 3D (vfunc
//                                                0x380) with a collision object (NiAVObject +0x40 -> bhk body +0x20
//                                                -> hkpRigidBody +0x10): position (Havok and game units), linear /
//                                                angular velocity, motion type, quality, collision filter info,
//                                                the hkpWorld and its gravity (+0x20). For "clutter is thrown off
//                                                the tables" (2026-11-16): bodies over time, ours vs retail
//   <ms> dumpface <form id hex>                  log the actor's BSFaceGenAnimationData (vfunc +0x318): the twelve
//                                                keyframe arrays at +0x20 .. +0x180 (values +0x10, count +0x18), the
//                                                state bytes at +0x200 .. +0x21F and the lip sync pointer +0x228.
//                                                For "no lip sync" (2026-11-15): morph values over time, ours vs retail
//   <ms> dumpai <form id hex>                    log the actor's AI state: position, parent cell, process (+0xF8) and
//                                                its level (+0x137), middle-high / high data pointers, the current
//                                                package (process +0x20: form id, type byte +0x24, flags +0x20), its
//                                                procedure index (+0x34), target handle (+0x30), hour / date last
//                                                processed (+0x48 / +0x4C). For "NPCs stay at their editor positions,
//                                                scenes do not start" (2026-11-15): ours vs retail over time
//   <ms> peek <form id hex> <offset hex> <len>   hex dump of <len> bytes (<= 256) of the form's object at <offset>
//                                                (quest stage / flags, scene state, package data: raw, ours vs retail)
//   <ms> peekf <getter va hex> <chain|-> <len>   hex + float dump of <len> bytes (<= 1024) reached from a singleton
//                                                getter: p = ((void* (*)())<retail va>)(), then for every hex offset
//                                                of the comma list p = *(void**)(p + off); `-` = no hop. E.g. the
//                                                sun's NiDirectionalLight: `peekf 1401c7d00 80,38 320` (Sky::
//                                                GetSingleton -> sun +0x80 -> light +0x38). `@<va>` instead of the
//                                                getter starts at the ADDRESS of the retail global <va>, e.g. the
//                                                main ShadowSceneNode: `peekf @1420d68b0 0 640`; a chain entry
//                                                `+<off>` adds the offset without loading. For "no sunlight"
//                                                (2026-11-16): engine objects that are not forms, ours vs retail
//   <ms> gfx <MenuClass> <variable path>         log a Scaleform variable of an open menu (the menu on UI's menu stack
//                                                whose RTTI class is <MenuClass>, e.g. HUDMenu, or `%<n>` = the n-th
//                                                menu of the stack (class names our build lacks); its GFxMovieView at
//                                                +0x10, GetVariable = vfunc +0x88), e.g.
//                                                `gfx HUDMenu _root.HUDMovieBaseInstance.RolloverButton_tf.htmlText`.
//                                                Runs on the main thread (like `console`). For "the activate prompt
//                                                has no key image" (2026-11-15): HUD state, ours vs retail
//   <ms> callf <va hex> <form id hex|0>          call the function at retail VA <va> with one argument, the form
//                                                <form id> (TESForm::LookupByID; 0 = nullptr), on the main thread
//                                                (like `console`), e.g. Papyrus Game.ShowTrainingMenu's body:
//                                                `callf 140992270 0001348C` (Faendal). For menus no console command
//                                                opens (2026-11-22, TrainingMenu close crash)
//   <ms> callf <va hex> <arg> [<arg> ... up to 6]  more arguments (cover3, 2026-11-22): each <arg> is a form id (hex,
//                                                looked up; 0 = nullptr), `=<hex>` a raw integer (not `#`: it starts a comment), and the 4th may be
//                                                `f<float>` (passed in xmm3, e.g. a Papyrus native's float). Papyrus
//                                                natives take (vm, stackId, self, args...): `callf 140a002a0 =0 =0
//                                                00000014 00013E09` = Actor.EquipShout(player, shout) with no VM
//                                                (fine while the native does not report an error)
//   <ms> menus                                  log UI's menu stack (RTTI class of every open menu) and numPausesGame
//   <ms> stacks                                  log the call stack of every other thread (suspended briefly): for hangs,
//                                                e.g. after a console `save` the main thread never comes back (11-08)
//   <ms> rec <path> [fps] [scale] [va|v|a]      record video (Present frames, every 1000/fps ms, back buffer / scale)
//                                                and/or the game's sound (XAudio2 mastering voice; needs env REC_AUDIO=1
//                                                and the mute hook) to <path>.rgb/.vid.txt/.wav/... (scaffold/reccap.h;
//                                                defaults 15 fps, scale 2, va). Assembled by tools/play/avcheck.py
//   <ms> rec_stop                                stop recording and finalise the files (`exit` also does)
//   <ms> release_all                             all keys / buttons up, sticks centred
//   <ms> exit [code]                             end the process (the run's natural end)
// Every executed command and the first synthetic events actually delivered to the game (64 key, 8 mouse) are logged with the
// prefix "input:".
#pragma once
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "reccap.h"   // `rec` / `rec_stop`

namespace inputscript {

struct Env {
    void (*log)(const char* line);        // one line, no newline
    void* (*player)();                    // PlayerCharacter* (TESObjectREFR) or nullptr
    void (*console)(const char* cmd);     // run one console command
    void (*exit_process)(int code);
    void* (*ui)();                        // the UI singleton (numPausesGame at +0x160) or nullptr: not checked
    void (*shot)(const char* name);       // `shot <name>` (d3dshot.h request) or nullptr: not supported
    void* (*form)(unsigned id);           // TESForm::LookupByID (for `dump3d`) or nullptr
    const char* (*classname)(void* obj);  // RTTI class of an object (for `dump3d`) or nullptr
    void (*stacks)();                     // log every other thread's stack (for `stacks`) or nullptr
    void (*console_flush)();              // run the game's queued console scripts now, on the calling (main)
                                          // thread (drain of the queue Console::ExecuteCommand pushes to), or
                                          // nullptr: commands stay with the game's own drain (job list)
    void* (*func)(unsigned long long va); // address of the function at retail VA <va> in this process (for
                                          // `peekf`) or nullptr
    void* (*data)(unsigned long long va); // address of the global at retail VA <va> (for `peekf @<va>`) or nullptr
};

enum Op { OP_KEY, OP_MOUSE, OP_MBTN, OP_WHEEL, OP_PSTICK, OP_PTRIG, OP_PBTN, OP_PCONN, OP_CONSOLE, OP_POS, OP_WAIT,
          OP_LOG, OP_RELEASE, OP_EXIT, OP_SHOT, OP_DUMP3D, OP_STACKS, OP_REC, OP_RECSTOP, OP_TYPE, OP_DUMPCC, OP_DUMPFACE, OP_GFX, OP_DUMPAI, OP_PEEK, OP_PEEKF, OP_DUMPRB, OP_CALLF, OP_MENUS };
enum Act { ACT_UP = 0, ACT_DOWN = 1, ACT_TAP = 2 };
struct Cmd {
    DWORD ms;
    int op, a, b, c, d;
    int line;
    char text[200];
};

static Env g_env;
static Cmd* g_cmds;
static int g_ncmds;
static HANDLE g_start_ev;
static volatile LONG g_started;
static volatile LONG g_delivered, g_delivered_mouse;   // synthetic events logged so far (64 keys, 8 mouse)
// `console` on the main thread: the driver hands the command over, main_poll() (message loop) runs it
static volatile LONG g_mt_state;            // 0 idle, 1 handed over, 2 running on the main thread, 3 done
static char g_mt_text[200];
static HANDLE g_mt_done;
static volatile ULONGLONG g_mt_poll_tick;   // last main_poll() call (0: the integrator never polls)
static bool g_uses_shot;                                // the script has a `shot` line (the integrator hooks Present)

// scripted state (written by the driver thread, read by the hooks)
static volatile LONG g_key_want[256];
static unsigned char g_key_told[256];  // what the keyboard GetDeviceData wrapper last reported (main thread only)
static volatile LONG g_mdx, g_mdy, g_mdz;
static volatile LONG g_mbtn[8];
static volatile LONG g_pad_on;
static volatile LONG g_pad_buttons, g_pad_lt, g_pad_rt, g_pad_lx, g_pad_ly, g_pad_rx, g_pad_ry;
static volatile LONG g_pad_packet;

static void say(const char* fmt, ...) {
    if (!g_env.log) return;
    char b[512];
    int n = _snprintf_s(b, _TRUNCATE, "input: ");
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(b + n, sizeof b - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    g_env.log(b);
}

// ---- names -----------------------------------------------------------------------------------------------------
struct Name { const char* n; int v; };
static const Name kKeys[] = {
    {"ESC", 0x01}, {"ESCAPE", 0x01}, {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06}, {"6", 0x07},
    {"7", 0x08}, {"8", 0x09}, {"9", 0x0A}, {"0", 0x0B}, {"MINUS", 0x0C}, {"EQUALS", 0x0D}, {"BACKSPACE", 0x0E},
    {"BACK", 0x0E}, {"TAB", 0x0F}, {"Q", 0x10}, {"W", 0x11}, {"E", 0x12}, {"R", 0x13}, {"T", 0x14}, {"Y", 0x15},
    {"U", 0x16}, {"I", 0x17}, {"O", 0x18}, {"P", 0x19}, {"LBRACKET", 0x1A}, {"RBRACKET", 0x1B}, {"ENTER", 0x1C},
    {"RETURN", 0x1C}, {"LCTRL", 0x1D}, {"A", 0x1E}, {"S", 0x1F}, {"D", 0x20}, {"F", 0x21}, {"G", 0x22}, {"H", 0x23},
    {"J", 0x24}, {"K", 0x25}, {"L", 0x26}, {"SEMICOLON", 0x27}, {"APOSTROPHE", 0x28}, {"GRAVE", 0x29},
    {"TILDE", 0x29}, {"LSHIFT", 0x2A}, {"BACKSLASH", 0x2B}, {"Z", 0x2C}, {"X", 0x2D}, {"C", 0x2E}, {"V", 0x2F},
    {"B", 0x30}, {"N", 0x31}, {"M", 0x32}, {"COMMA", 0x33}, {"PERIOD", 0x34}, {"SLASH", 0x35}, {"RSHIFT", 0x36},
    {"MULTIPLY", 0x37}, {"LALT", 0x38}, {"SPACE", 0x39}, {"CAPSLOCK", 0x3A}, {"F1", 0x3B}, {"F2", 0x3C},
    {"F3", 0x3D}, {"F4", 0x3E}, {"F5", 0x3F}, {"F6", 0x40}, {"F7", 0x41}, {"F8", 0x42}, {"F9", 0x43}, {"F10", 0x44},
    {"F11", 0x57}, {"F12", 0x58}, {"RCTRL", 0x9D}, {"RALT", 0xB8}, {"HOME", 0xC7}, {"UP", 0xC8}, {"PGUP", 0xC9},
    {"LEFT", 0xCB}, {"RIGHT", 0xCD}, {"END", 0xCF}, {"DOWN", 0xD0}, {"PGDN", 0xD1}, {"INSERT", 0xD2},
    {"DELETE", 0xD3},
};
static const Name kPadButtons[] = {
    {"DUP", 0x0001}, {"DDOWN", 0x0002}, {"DLEFT", 0x0004}, {"DRIGHT", 0x0008}, {"START", 0x0010}, {"BACK", 0x0020},
    {"LTHUMB", 0x0040}, {"RTHUMB", 0x0080}, {"LB", 0x0100}, {"RB", 0x0200}, {"A", 0x1000}, {"B", 0x2000},
    {"X", 0x4000}, {"Y", 0x8000},
};
static int lookup(const Name* t, size_t n, const char* s) {
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (int)strtol(s, nullptr, 16);
    for (size_t i = 0; i < n; ++i)
        if (!_stricmp(t[i].n, s)) return t[i].v;
    return -1;
}
static int parse_act(const char* s) {
    if (!_stricmp(s, "down")) return ACT_DOWN;
    if (!_stricmp(s, "up")) return ACT_UP;
    if (!_stricmp(s, "tap")) return ACT_TAP;
    return -1;
}

// ---- parser ----------------------------------------------------------------------------------------------------
static bool parse(const char* src) {
    int cap = 64;
    g_cmds = (Cmd*)calloc(cap, sizeof(Cmd));
    g_ncmds = 0;
    int lineno = 0, bad = 0;
    for (const char* p = src; *p;) {
        const char* e = p;
        while (*e && *e != '\n') ++e;
        char ln[512];
        size_t len = (size_t)(e - p) < sizeof ln - 1 ? (size_t)(e - p) : sizeof ln - 1;
        memcpy(ln, p, len);
        ln[len] = 0;
        p = *e ? e + 1 : e;
        ++lineno;
        if (char* h = strchr(ln, '#')) *h = 0;
        char* s = ln;
        while (*s == ' ' || *s == '\t') ++s;
        char* end = s + strlen(s);
        while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = 0;
        if (!*s) continue;
        Cmd c = {};
        c.line = lineno;
        char* q;
        c.ms = (DWORD)strtoul(s, &q, 10);
        if (q == s) { say("line %d: no time: %s", lineno, s); ++bad; continue; }
        while (*q == ' ' || *q == '\t') ++q;
        char op[32] = "", t1[64] = "", t2[64] = "", t3[64] = "", t4[64] = "";
        int n = sscanf_s(q, "%31s %63s %63s %63s %63s", op, (unsigned)sizeof op, t1, (unsigned)sizeof t1, t2,
                         (unsigned)sizeof t2, t3, (unsigned)sizeof t3, t4, (unsigned)sizeof t4);
        const char* rest = q + strlen(op);
        while (*rest == ' ' || *rest == '\t') ++rest;
        bool ok = true;
        if (!_stricmp(op, "key")) {
            c.op = OP_KEY;
            c.a = lookup(kKeys, sizeof kKeys / sizeof *kKeys, t1);
            c.b = parse_act(t2);
            c.c = n >= 4 ? atoi(t3) : 80;
            ok = n >= 3 && c.a > 0 && c.a < 256 && c.b >= 0;
        } else if (!_stricmp(op, "mouse")) {
            c.op = OP_MOUSE;
            c.a = atoi(t1);
            c.b = atoi(t2);
            c.c = n >= 4 ? atoi(t3) : 0;
            ok = n >= 3;
        } else if (!_stricmp(op, "mouse_button")) {
            c.op = OP_MBTN;
            c.a = atoi(t1);
            c.b = parse_act(t2);
            c.c = n >= 4 ? atoi(t3) : 80;
            ok = n >= 3 && c.a >= 0 && c.a < 8 && c.b >= 0;
        } else if (!_stricmp(op, "wheel")) {
            c.op = OP_WHEEL;
            c.a = atoi(t1);
            ok = n >= 2;
        } else if (!_stricmp(op, "pad")) {
            if (!_stricmp(t1, "stick")) {
                c.op = OP_PSTICK;
                c.a = (t2[0] == 'r' || t2[0] == 'R');
                c.b = atoi(t3);
                c.c = atoi(t4);
                ok = n >= 5;
            } else if (!_stricmp(t1, "trigger")) {
                c.op = OP_PTRIG;
                c.a = (t2[0] == 'r' || t2[0] == 'R');
                c.b = atoi(t3);
                ok = n >= 4;
            } else if (!_stricmp(t1, "button")) {
                c.op = OP_PBTN;
                c.a = lookup(kPadButtons, sizeof kPadButtons / sizeof *kPadButtons, t2);
                c.b = parse_act(t3);
                c.c = n >= 5 ? atoi(t4) : 80;
                ok = n >= 4 && c.a > 0 && c.b >= 0;
            } else if (!_stricmp(t1, "connect") || !_stricmp(t1, "disconnect")) {
                c.op = OP_PCONN;
                c.a = !_stricmp(t1, "connect");
            } else {
                ok = false;
            }
        } else if (!_stricmp(op, "console") || !_stricmp(op, "log") || !_stricmp(op, "pos") || !_stricmp(op, "shot")) {
            c.op = !_stricmp(op, "console") ? OP_CONSOLE : !_stricmp(op, "log") ? OP_LOG : !_stricmp(op, "shot") ? OP_SHOT
                                                                                                                 : OP_POS;
            strncpy_s(c.text, rest, _TRUNCATE);
            ok = (c.op != OP_CONSOLE && c.op != OP_SHOT) || c.text[0];
            if (c.op == OP_SHOT) g_uses_shot = true;
        } else if (!_stricmp(op, "type")) {   // type <text>: WM_CHAR per character (text fields: console, names)
            c.op = OP_TYPE;
            strncpy_s(c.text, rest, _TRUNCATE);
            ok = c.text[0] != 0;
        } else if (!_stricmp(op, "wait_ingame")) {
            c.op = OP_WAIT;
            c.a = n >= 2 ? atoi(t1) : 120000;
        } else if (!_stricmp(op, "dump3d") && n >= 2) {
            c.op = OP_DUMP3D;
            c.a = (int)strtoul(t1, nullptr, 16);
            c.b = n >= 3 ? atoi(t2) : 4;
            c.c = n >= 4 && !_stricmp(t3, "fp");   // the first-person 3D (player)
        } else if (!_stricmp(op, "dumpcc") && n >= 2) {
            c.op = OP_DUMPCC;
            c.a = (int)strtoul(t1, nullptr, 16);
        } else if (!_stricmp(op, "dumprb") && n >= 2) {
            c.op = OP_DUMPRB;
            c.a = (int)strtoul(t1, nullptr, 16);
        } else if (!_stricmp(op, "dumpface") && n >= 2) {
            c.op = OP_DUMPFACE;
            c.a = (int)strtoul(t1, nullptr, 16);
        } else if (!_stricmp(op, "dumpai") && n >= 2) {
            c.op = OP_DUMPAI;
            c.a = (int)strtoul(t1, nullptr, 16);
        } else if (!_stricmp(op, "peek") && n >= 4) {   // peek <form id> <offset hex> <len>
            c.op = OP_PEEK;
            c.a = (int)strtoul(t1, nullptr, 16);
            c.b = (int)strtoul(t2, nullptr, 16);
            c.c = atoi(t3);
        } else if (!_stricmp(op, "peekf") && n >= 4) {   // peekf <getter va> <chain|-> <len>
            c.op = OP_PEEKF;
            strncpy_s(c.text, rest, _TRUNCATE);
        } else if (!_stricmp(op, "gfx") && n >= 3) {   // gfx <MenuClass> <path>
            c.op = OP_GFX;
            strncpy_s(c.text, rest, _TRUNCATE);
        } else if (!_stricmp(op, "rec") && n >= 2) {   // rec <path> [fps] [scale] [va|v|a]
            c.op = OP_REC;
            strncpy_s(c.text, t1, _TRUNCATE);
            c.a = n >= 3 ? atoi(t2) : 15;
            c.b = n >= 4 ? atoi(t3) : 2;
            c.c = n >= 5 ? ((strchr(t4, 'v') || strchr(t4, 'V') ? reccap::REC_V : 0) |
                            (strchr(t4, 'a') || strchr(t4, 'A') ? reccap::REC_A : 0))
                         : (reccap::REC_V | reccap::REC_A);
            g_uses_shot = true;   // the integrator hooks Present (frames, and the frame-time channel)
        } else if (!_stricmp(op, "rec_stop")) {
            c.op = OP_RECSTOP;
        } else if (!_stricmp(op, "callf") && n >= 2) {   // callf <va> [form id]
            c.op = OP_CALLF;
            strncpy_s(c.text, rest, _TRUNCATE);
        } else if (!_stricmp(op, "menus")) {
            c.op = OP_MENUS;
        } else if (!_stricmp(op, "stacks")) {
            c.op = OP_STACKS;
        } else if (!_stricmp(op, "release_all")) {
            c.op = OP_RELEASE;
        } else if (!_stricmp(op, "exit")) {
            c.op = OP_EXIT;
            c.a = n >= 2 ? atoi(t1) : 0;
        } else {
            ok = false;
        }
        if (!ok) { say("line %d: cannot parse: %s", lineno, s); ++bad; continue; }
        if (g_ncmds == cap) {
            cap *= 2;
            g_cmds = (Cmd*)realloc(g_cmds, cap * sizeof(Cmd));
        }
        g_cmds[g_ncmds++] = c;
    }
    say("script: %d commands, %d bad lines", g_ncmds, bad);
    return bad == 0;
}

// ---- reading the player (fault-safe) ---------------------------------------------------------------------------
struct PlayerInfo { void* p; float x, y, z, yaw; void* cell; void* loaded; };
static bool read_player(PlayerInfo* o) {   // no C++ objects here: __try only
    memset(o, 0, sizeof *o);
    if (!g_env.player) return false;
    __try {
        char* p = (char*)g_env.player();
        o->p = p;
        if (!p) return false;
        // TESObjectREFR (SE): data.angle at +0x48 (x, y, z rad), data.location at +0x54, parentCell +0x60,
        // loadedData +0x68
        o->yaw = *(float*)(p + 0x50);
        o->x = *(float*)(p + 0x54);
        o->y = *(float*)(p + 0x58);
        o->z = *(float*)(p + 0x5c);
        o->cell = *(void**)(p + 0x60);
        o->loaded = *(void**)(p + 0x68);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// ---- dump3d: a reference's scene graph (NiAVObject: name +0x10, world rotate +0x7C / translate +0xA0 / scale +0xAC,
// bound centre +0xE4 radius +0xF0, flags +0xF4; NiNode children +0x118, count u16 +0x122) ----
static void dump_node(char* o, int depth, int max_depth, int* budget) {   // __try in the caller
    if (!o || *budget <= 0) return;
    --*budget;
    const char* cls = g_env.classname ? g_env.classname(o) : "?";
    const char* nm = *(const char**)(o + 0x10);
    float* w = (float*)(o + 0xA0);
    float sc = *(float*)(o + 0xAC);
    float rad = *(float*)(o + 0xF0);
    unsigned fl = *(unsigned*)(o + 0xF4);
    bool node = cls && strstr(cls, "Node") != nullptr;
    unsigned short nch = node ? *(unsigned short*)(o + 0x122) : 0;
    say("dump3d: %*s%s \"%s\" flags=%08x%s world=(%.1f, %.1f, %.1f) scale=%.3f bound r=%.1f%s", depth * 2, "", cls ? cls : "?",
        nm ? nm : "", fl, (fl & 1) ? " HIDDEN" : "", w[0], w[1], w[2], sc, rad, node ? "" : "");
    // BSFlattenedBoneTree (an actor's skeleton): its bones are a flat array, not children. numBones +0x128, entries +0x130,
    // 0x80 each (retail sub_140ef4f50: local NiTransform +0, world NiTransform +0x34 (translate +0x58), parent short +0x68,
    // linked node +0x70, name +0x78)
    if (cls && !strcmp(cls, "BSFlattenedBoneTree") && depth < max_depth) {
        unsigned nb = *(unsigned*)(o + 0x128);
        char* be = *(char**)(o + 0x130);
        float* tw = (float*)(o + 0x7c);   // the tree's own world transform: the parent of root bones (parent < 0)
        say("dump3d: %*s  rawroot %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.4f %.4f %.4f %.5f", (depth + 1) * 2, "", tw[0],
            tw[1], tw[2], tw[3], tw[4], tw[5], tw[6], tw[7], tw[8], tw[9], tw[10], tw[11], tw[12]);
        for (unsigned i = 0; be && i < nb && i < 256 && *budget > 0; ++i, --*budget) {
            char* e = be + 0x80ull * i;
            const char* bn = *(const char**)(e + 0x78);
            float* lr = (float*)e;               // local rotate (3x3)
            float* wt = (float*)(e + 0x58);          // world translate
            say("dump3d: %*sbone %3u \"%s\"%s parent=%d world=(%.2f, %.2f, %.2f) local_rot=(%.3f %.3f %.3f / %.3f %.3f %.3f / "
                "%.3f %.3f %.3f) lscale=%.3f", (depth + 1) * 2, "", i, bn ? bn : "", *(void**)(e + 0x70) ? " LINKED" : "", (int)*(short*)(e + 0x68), wt[0], wt[1], wt[2],
                lr[0], lr[1], lr[2], lr[3], lr[4], lr[5], lr[6], lr[7], lr[8], *(float*)(e + 0x30));
            if (char* ln = *(char**)(e + 0x70)) {   // the linked NiNode's own local (+0x48) -- should track the bone's
                float* nl = (float*)(ln + 0x48);
                say("dump3d: %*s  nodeloc %3u %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.4f %.4f %.4f %.5f", (depth + 1) * 2, "",
                    i, nl[0], nl[1], nl[2], nl[3], nl[4], nl[5], nl[6], nl[7], nl[8], nl[9], nl[10], nl[11], nl[12]);
            }
            // the raw 13+13 floats (local rot9 trans3 scale, world rot9 trans3 scale) for offline checks (bonecheck.py)
            float* f = (float*)e;
            say("dump3d: %*s  raw %3u %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.4f %.4f %.4f %.5f | %.5f %.5f %.5f %.5f %.5f "
                "%.5f %.5f %.5f %.5f %.4f %.4f %.4f %.5f", (depth + 1) * 2, "", i, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
                f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19], f[20], f[21], f[22], f[23],
                f[24], f[25]);
        }
    }
    if (node && depth < max_depth) {
        char** ch = *(char***)(o + 0x118);
        for (unsigned i = 0; i < nch && i < 64; ++i)
            if (ch && ch[i]) dump_node(ch[i], depth + 1, max_depth, budget);
    }
}
static void dump3d(unsigned id, int max_depth, bool fp) {
    if (!g_env.form) { say("dump3d: no form lookup in this integrator"); return; }
    __try {
        char* ref = (char*)g_env.form(id);
        if (!ref) { say("dump3d: %08x not found", id); return; }
        float* pos = (float*)(ref + 0x54);
        say("dump3d: %08x %s at (%.1f, %.1f, %.1f) cell=%p flags=%08x", id, g_env.classname ? g_env.classname(ref) : "?", pos[0],
            pos[1], pos[2], *(void**)(ref + 0x60), *(unsigned*)(ref + 0x10));
        // slot 0x70 (+0x380) is Get3D2(): the CURRENT 3D (for the player: first person unless the third-person model is
        // visible). `fp` reads the player's first-person 3D directly (PlayerCharacter +0x900, see sub_140747af0)
        char* root = fp ? *(char**)(ref + 0x900) : (char*)(*(void* (**)(void*))(*(char**)ref + 0x380))(ref);
        if (!root) { say("dump3d: %08x has no 3D", id); return; }
        int budget = 1200;
        dump_node(root, 0, max_depth, &budget);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("dump3d: %08x: fault while reading", id);
    }
}
// `dumpcc`: the actor's bhkCharacterController. Offsets (1.7.104): Actor +0xF8 process, process +0x8 middle-high data,
// +0x250 the controller (retail sub_140722110); controller fields as in CommonLib's bhkCharacterController (+0x1E0
// hkpCharacterContext: state at +0x20/+0x24; +0x218 flags; +0x234 center .. +0x260 actorHeight); the rigid-body
// controller's body: +0x350 -> +0x20 hkpRigidBody (transform translation +0x1A0, linear velocity +0x230).
static void dumpcc(unsigned id) {
    if (!g_env.form) { say("dumpcc: no form lookup in this integrator"); return; }
    __try {
        char* ref = (char*)g_env.form(id);
        if (!ref) { say("dumpcc: %08x not found", id); return; }
        float* pos = (float*)(ref + 0x54);
        char* proc = *(char**)(ref + 0xF8);
        char* mh = proc ? *(char**)(proc + 8) : nullptr;
        float* ang = (float*)(ref + 0x48);
        char* node = (*(char* (**)(char*))(*(char**)ref + 0x380))(ref);   // Get3D2; world rotation at +0x7C
        say("dumpcc: %08x angle=(%.1f, %.1f, %.1f) deg flystate=%u up.z=%.3f (1 = the 3D stands upright)", id, ang[0] * 57.29578f,
            ang[1] * 57.29578f, ang[2] * 57.29578f, (*(unsigned*)(ref + 0xC8) >> 18) & 7, node ? ((float*)(node + 0x7C))[8] : -9.0f);
        char* cc = mh ? *(char**)(mh + 0x250) : nullptr;
        if (!cc) {
            say("dumpcc: %08x at (%.1f, %.1f, %.1f) process=%p middlehigh=%p: no controller", id, pos[0], pos[1], pos[2],
                proc, mh);
            return;
        }
        const char* cls = g_env.classname ? g_env.classname(cc) : "?";
        float* f = (float*)cc;
        unsigned* u = (unsigned*)cc;
        say("dumpcc: %08x %s at (%.2f, %.2f, %.2f) state=%u prev=%u flags=%08x fallStart=%.2f fallTime=%.3f center=%.3f "
            "height=%.3f scale=%.3f gravity=%.3f support=%p",
            id, cls, pos[0], pos[1], pos[2], u[(0x1E0 + 0x20) / 4], u[(0x1E0 + 0x24) / 4], u[0x218 / 4], f[0x240 / 4],
            f[0x244 / 4], f[0x234 / 4], f[0x260 / 4], f[0x258 / 4], f[0x248 / 4], *(void**)(cc + 0x2B0));
        say("dumpcc:   outVel=(%.3f, %.3f, %.3f) initVel=(%.3f, %.3f, %.3f) velMod=(%.3f, %.3f, %.3f) dir=(%.3f, %.3f, %.3f) "
            "supportNorm=(%.3f, %.3f, %.3f) surf: state=%u n=(%.3f, %.3f, %.3f) v=(%.3f, %.3f, %.3f)",
            f[0x90 / 4], f[0x94 / 4], f[0x98 / 4], f[0xA0 / 4], f[0xA4 / 4], f[0xA8 / 4], f[0xB0 / 4], f[0xB4 / 4],
            f[0xB8 / 4], f[0xC0 / 4], f[0xC4 / 4], f[0xC8 / 4], f[0x110 / 4], f[0x114 / 4], f[0x118 / 4],
            u[0x1A0 / 4], f[0x1B0 / 4], f[0x1B4 / 4], f[0x1B8 / 4], f[0x1C0 / 4], f[0x1C4 / 4], f[0x1C8 / 4]);
        say("dumpcc:   bound c=(%.2f, %.2f, %.2f) e=(%.2f, %.2f, %.2f) | 220: %.3f %.3f %.3f %.3f %.3f | 238: %.3f %.3f | "
            "24c: %.3f %.3f %.3f | 25c: %.3f | 264: %.3f %u",
            f[0x120 / 4], f[0x124 / 4], f[0x128 / 4], f[0x12C / 4], f[0x130 / 4], f[0x134 / 4], f[0x220 / 4],
            f[0x224 / 4], f[0x228 / 4], f[0x22C / 4], f[0x230 / 4], f[0x238 / 4], f[0x23C / 4], f[0x24C / 4],
            f[0x250 / 4], f[0x254 / 4], f[0x25C / 4], f[0x264 / 4], u[0x268 / 4]);
        if (strstr(cls, "RigidBody") || (!strstr(cls, "Proxy") && !strstr(cls, "141a895"))) {   // boot host: class name unknown
            char* w = *(char**)(cc + 0x350);
            char* rb = w ? *(char**)(w + 0x20) : nullptr;
            if (rb) {
                float* t = (float*)(rb + 0x1A0);
                float* v = (float*)(rb + 0x230);   // hkpMotion +0xE0 m_linearVelocity
                say("dumpcc:   body %p world=%p pos=(%.4f, %.4f, %.4f) [x69.99 = (%.1f, %.1f, %.1f)] vel=(%.3f, %.3f, %.3f) "
                    "motionType=%u filter=%08x shape=%p",
                    rb, *(void**)(rb + 0x10), t[0], t[1], t[2], t[0] * 69.99125f, t[1] * 69.99125f, t[2] * 69.99125f,
                    v[0], v[1], v[2], (unsigned)*(unsigned char*)(rb + 0x150 + 0x10), *(unsigned*)(rb + 0x20 + 0x2C),
                    *(void**)(rb + 0x20));
            } else {
                say("dumpcc:   no rigid body (wrapper %p)", w);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("dumpcc: %08x: fault while reading", id);
    }
}
// `dumpface`: the actor's BSFaceGenAnimationData, from the reference's vfunc +0x318 (retail Actor::Update
// sub_14068e150 fetches it that way before sub_1404248d0). Keyframe objects (0x20 bytes each) at +0x20 .. +0x180:
// float array at +0x10, count at +0x18 (retail sub_140424ae0 reads +0x110 / +0x118 of the one at +0x100).
static void dumpface(unsigned id) {
    if (!g_env.form) { say("dumpface: no form lookup in this integrator"); return; }
    __try {
        char* ref = (char*)g_env.form(id);
        if (!ref) { say("dumpface: %08x not found", id); return; }
        char* fd = (*(char* (**)(char*))(*(char**)ref + 0x318))(ref);
        if (!fd) { say("dumpface: %08x no face animation data", id); return; }
        unsigned char* b = (unsigned char*)fd + 0x200;
        say("dumpface: %08x data=%p +200: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x "
            "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x lip=%p", id, fd,
            b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15],
            b[16], b[17], b[18], b[19], b[20], b[21], b[22], b[23], b[24], b[25], b[26], b[27], b[28], b[29], b[30], b[31],
            *(void**)(fd + 0x228));
        for (int k = 0; k < 12; ++k) {
            char* kf = fd + 0x20 + k * 0x20;
            float* v = *(float**)(kf + 0x10);
            unsigned n = *(unsigned*)(kf + 0x18);
            char line[700];
            int o = 0;
            bool any = false;
            for (unsigned i = 0; v && i < n && i < 64 && o < 640; ++i) {
                if (v[i] != 0.0f) any = true;
                o += sprintf_s(line + o, sizeof line - o, " %.3f", v[i]);
            }
            line[o] = 0;
            say("dumpface:   kf+%03x n=%u %s%s", 0x20 + k * 0x20, n, any ? "NONZERO" : "zero", any ? line : "");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("dumpface: %08x: fault while reading", id);
    }
}
// `dumpai`: the actor's AI state. Offsets (1.7.104): Actor +0xF8 AIProcess; AIProcess +0x0 middle low, +0x8 middle
// high, +0x10 high, +0x18 ActorPackage {lock +0, TESPackage* +8, data +0x10, target handle +0x18, procedure index
// +0x1C, start time +0x20, flags +0x24}, +0x48 hour / +0x4C date last processed, +0x137 process level (0 high,
// 1 middle high, 2 middle low, 3 low). TESForm id +0x14; TESPackage PACKAGE_DATA +0x20 (flags u32, type u8 +0x24).
static void dumpai(unsigned id) {
    if (!g_env.form) { say("dumpai: no form lookup in this integrator"); return; }
    __try {
        char* ref = (char*)g_env.form(id);
        if (!ref) { say("dumpai: %08x not found", id); return; }
        float* pos = (float*)(ref + 0x54);
        char* cell = *(char**)(ref + 0x60);
        char* proc = *(char**)(ref + 0xF8);
        if (!proc) {
            say("dumpai: %08x at (%.1f, %.1f, %.1f) cell=%08x refflags=%08x: no process", id, pos[0], pos[1], pos[2],
                cell ? *(unsigned*)(cell + 0x14) : 0, *(unsigned*)(ref + 0x10));
            return;
        }
        char* pkg = *(char**)(proc + 0x20);
        say("dumpai: %08x at (%.1f, %.1f, %.1f) cell=%08x refflags=%08x level=%u ml=%d mh=%d hi=%d pkg=%08x type=%u "
            "pkgflags=%08x data=%d proc#=%d target=%08x start=%.3f aflags=%08x hour=%.3f date=%.4f lowflags=%02x",
            id, pos[0], pos[1], pos[2], cell ? *(unsigned*)(cell + 0x14) : 0, *(unsigned*)(ref + 0x10),
            (unsigned)*(unsigned char*)(proc + 0x137), *(void**)proc != nullptr, *(void**)(proc + 8) != nullptr,
            *(void**)(proc + 0x10) != nullptr, pkg ? *(unsigned*)(pkg + 0x14) : 0,
            pkg ? (unsigned)*(unsigned char*)(pkg + 0x24) : 0, pkg ? *(unsigned*)(pkg + 0x20) : 0,
            *(void**)(proc + 0x28) != nullptr, *(int*)(proc + 0x34), *(unsigned*)(proc + 0x30), *(float*)(proc + 0x38),
            *(unsigned*)(proc + 0x3C), *(float*)(proc + 0x48), *(float*)(proc + 0x4C),
            (unsigned)*(unsigned char*)(proc + 0x136));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("dumpai: %08x: fault while reading", id);
    }
}
// `peek`: raw bytes of a form's object.
static void peek(unsigned id, unsigned off, int len) {
    if (!g_env.form) { say("peek: no form lookup in this integrator"); return; }
    if (len < 1) len = 1;
    if (len > 256) len = 256;
    __try {
        unsigned char* f = (unsigned char*)g_env.form(id);
        if (!f) { say("peek: %08x not found", id); return; }
        for (int i = 0; i < len; i += 16) {
            char line[80];
            int o = 0;
            for (int k = i; k < len && k < i + 16; ++k) o += sprintf_s(line + o, sizeof line - o, " %02x", f[off + k]);
            say("peek: %08x +%03x:%s", id, off + i, line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("peek: %08x: fault while reading", id);
    }
}
// `dumprb`: the Havok rigid bodies of a reference's 3D. NiAVObject +0x40 collision object (bhkNiCollisionObject: body
// wrapper +0x20), bhkWorldObject +0x10 the hkpWorldObject; hkpRigidBody: world +0x10, collidable +0x20 (shape +0x20,
// filter info +0x4C), motion +0x150 (type byte +0x160, transform translation +0x1A0, linear velocity +0x230, angular
// +0x240) -- the offsets `dumpcc` uses; hkpWorld gravity +0x20.
static void dumprb_node(char* o, int depth, int* budget, int* found) {   // __try in the caller
    if (!o || *budget <= 0 || depth > 8) return;
    --*budget;
    const char* cls = g_env.classname ? g_env.classname(o) : "?";
    char* co = *(char**)(o + 0x40);
    char* wrap = co ? *(char**)(co + 0x20) : nullptr;
    char* rb = wrap ? *(char**)(wrap + 0x10) : nullptr;
    if (rb) {
        ++*found;
        const char* nm = *(const char**)(o + 0x10);
        float* t = (float*)(rb + 0x1A0);
        float* v = (float*)(rb + 0x230);
        float* w = (float*)(rb + 0x240);
        char* world = *(char**)(rb + 0x10);
        say("dumprb:   node \"%s\" body %p world=%p pos=(%.4f, %.4f, %.4f) [x69.99 = (%.1f, %.1f, %.1f)] vel=(%.3f, %.3f, %.3f) "
            "angvel=(%.3f, %.3f, %.3f) motionType=%u quality=%d filter=%08x coflags=%08x shape=%p",
            nm ? nm : "", rb, world, t[0], t[1], t[2], t[0] * 69.99125f, t[1] * 69.99125f, t[2] * 69.99125f, v[0], v[1], v[2],
            w[0], w[1], w[2], (unsigned)*(unsigned char*)(rb + 0x160), (int)*(signed char*)(rb + 0x20 + 0x29),
            *(unsigned*)(rb + 0x4C), *(unsigned*)(co + 0x28), *(void**)(rb + 0x20));
        char* island = *(char**)(rb + 0x130);   // hkpEntity::m_simulationIsland; island +0x32 = hkpSimulationIsland bitfield byte (retail cart at rest: 0x15)
        say("dumprb:     island=%p flags32=%02x (bits 0-1 isInActiveIslandsArray, 2-3 activeMark; island +0x30 %02x %02x %02x %02x)", island, island ? (int)*(unsigned char*)(island + 0x32) : -1,
            island ? *(unsigned char*)(island + 0x30) : 0, island ? *(unsigned char*)(island + 0x31) : 0,
            island ? *(unsigned char*)(island + 0x32) : 0, island ? *(unsigned char*)(island + 0x33) : 0);
        if (world) {
            float* g = (float*)(world + 0x20);
            say("dumprb:     world gravity=(%.3f, %.3f, %.3f, %.3f)", g[0], g[1], g[2], g[3]);
        }
    }
    if (cls && strstr(cls, "Node")) {
        unsigned short nch = *(unsigned short*)(o + 0x122);
        char** ch = *(char***)(o + 0x118);
        for (unsigned i = 0; ch && i < nch; ++i) dumprb_node(ch[i], depth + 1, budget, found);
    }
}
static void dumprb(unsigned id) {
    if (!g_env.form) { say("dumprb: no form lookup in this integrator"); return; }
    __try {
        char* ref = (char*)g_env.form(id);
        if (!ref) { say("dumprb: %08x not found", id); return; }
        float* pos = (float*)(ref + 0x54);
        float* rot = (float*)(ref + 0x48);
        char* root = (char*)(*(void* (**)(void*))(*(char**)ref + 0x380))(ref);
        say("dumprb: %08x at (%.1f, %.1f, %.1f) rot=(%.3f, %.3f, %.3f) 3d=%p", id, pos[0], pos[1], pos[2], rot[0], rot[1], rot[2],
            root);
        if (!root) return;
        int budget = 400, found = 0;
        dumprb_node(root, 0, &budget, &found);
        if (!found) say("dumprb:   no rigid body under the 3D");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("dumprb: %08x: fault while reading", id);
    }
}
// `peekf`: bytes reached from a singleton getter through a chain of pointer hops (see the header comment)
static void peekf(const char* spec) {
    char va[32] = {}, chain[120] = {};
    int len = 0;
    if (sscanf_s(spec, "%31s %119s %d", va, (unsigned)sizeof va, chain, (unsigned)sizeof chain, &len) != 3) {
        say("peekf: want <getter va> <chain|-> <len>");
        return;
    }
    if (!g_env.func) { say("peekf: no function lookup in this integrator"); return; }
    if (len < 4) len = 4;
    if (len > 1024) len = 1024;
    __try {
        unsigned char* p;
        if (va[0] == '@') {
            p = g_env.data ? (unsigned char*)g_env.data(_strtoui64(va + 1, nullptr, 16)) : nullptr;
            if (!p) { say("peekf: %s: global not found", va); return; }
        } else {
            void* fn = g_env.func(_strtoui64(va, nullptr, 16));
            if (!fn) { say("peekf: %s: function not found", va); return; }
            p = (unsigned char*)((void* (*)())fn)();
        }
        for (const char* s = chain; p && *s && *s != '-';) {
            char* e;
            bool add = *s == '+';   // +<off>: add the offset, no load
            unsigned long off = strtoul(add ? s + 1 : s, &e, 16);
            p = add ? p + off : *(unsigned char**)(p + off);
            s = *e == ',' ? e + 1 : e;
            if (e == s) break;
        }
        if (!p) { say("peekf: %s %s: null on the way", va, chain); return; }
        for (int i = 0; i < len; i += 16) {
            char line[200];
            int o = 0;
            for (int k = i; k < len && k < i + 16; k += 4) o += sprintf_s(line + o, sizeof line - o, " %08x", *(unsigned*)(p + k));
            o += sprintf_s(line + o, sizeof line - o, " |");
            for (int k = i; k < len && k < i + 16; k += 4) o += sprintf_s(line + o, sizeof line - o, " %.6g", *(float*)(p + k));
            say("peekf: %s %s +%03x:%s", va, chain, i, line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("peekf: %s %s: fault while reading", va, chain);
    }
}
// `gfx`: a Scaleform variable of an open menu. UI (1.7.104): menu stack BSTArray<GPtr<IMenu>> data +0x110, size
// +0x120; IMenu +0x10 = GFxMovieView*; GFxMovie::GetVariable(GFxValue*, const char*) = vtable +0x88 (GFx 3.3 header
// order; CreateObject = +0x68 is what HUDMenu::ProcessMessage sub_140933180 calls). GFxValue: {object interface,
// type, value}: type 2 bool, 3 number, 4 string (0x40 = managed: value -> const char*), 6 object, 7 array, 8 display
// object. A managed result is not released (one leaked reference per dump: a debug command).
static void gfxget(const char* spec) {
    char cls[64] = {}, path[180] = {};
    if (sscanf_s(spec, "%63s %179s", cls, (unsigned)sizeof cls, path, (unsigned)sizeof path) != 2) {
        say("gfx: want <MenuClass> <path>");
        return;
    }
    if (!g_env.ui || !g_env.classname) { say("gfx: no UI / class lookup in this integrator"); return; }
    __try {
        char* ui = (char*)g_env.ui();
        if (!ui) { say("gfx: no UI"); return; }
        char** stack = *(char***)(ui + 0x110);
        unsigned n = *(unsigned*)(ui + 0x120);
        char* menu = nullptr;
        for (unsigned i = 0; stack && i < n && i < 64; ++i) {
            const char* c = stack[i] ? g_env.classname(stack[i]) : nullptr;
            if (cls[0] == '%' ? i == (unsigned)atoi(cls + 1) : c && strstr(c, cls)) { menu = stack[i]; break; }
        }
        if (!menu) { say("gfx: %s %s = (menu not open; %u on the stack)", cls, path, n); return; }
        char* movie = *(char**)(menu + 0x10);
        if (!movie) { say("gfx: %s %s = (no movie)", cls, path); return; }
        struct Val { void* obj; unsigned type; unsigned pad; union { double num; bool b; const char* str; const char** mstr; void* p; }; };
        Val v = {};
        bool ok = (*(bool (**)(char*, Val*, const char*))(*(char**)movie + 0x88))(movie, &v, path);
        unsigned t = v.type & 0x8f;
        if (!ok) say("gfx: %s %s = (GetVariable failed)", cls, path);
        else if (t == 2) say("gfx: %s %s = bool %s", cls, path, v.b ? "true" : "false");
        else if (t == 3) say("gfx: %s %s = number %g", cls, path, v.num);
        else if (t == 4) {
            const char* str = (v.type & 0x40) ? *v.mstr : v.str;
            say("gfx: %s %s = string \"%s\"", cls, path, str ? str : "(null)");
        } else say("gfx: %s %s = type %#x (%s)", cls, path, v.type, t == 0 ? "undefined" : t == 1 ? "null" : t == 6 ? "object"
                                                                     : t == 7 ? "array" : t == 8 ? "display object" : "?");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("gfx: %s: fault", spec);
    }
}
// `callf <va> <form id>`: fn(form) (both hex); main thread when the integrator polls (see OP_CALLF)
static void callf(const char* spec) {
    unsigned long long va = 0;
    unsigned id = 0;
    if (sscanf_s(spec, "%llx %x", &va, &id) < 1) { say("callf: want <va hex> [form id hex]"); return; }
    if (!g_env.func) { say("callf: no function lookup in this integrator"); return; }
    void* fn = g_env.func(va);
    if (!fn) { say("callf: %llx: no such function", va); return; }
    // arguments after the va: form id (hex) | #<hex> raw | f<float> (4th only)
    void* a[6] = {};
    float f4 = 0.0f;
    bool use_f4 = false;
    int na = 0;
    const char* p = spec;
    while (*p && *p != ' ' && *p != '\t') ++p;   // skip the va
    while (na < 6) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        char tok[40];
        int k = 0;
        while (*p && *p != ' ' && *p != '\t' && k < 39) tok[k++] = *p++;
        tok[k] = 0;
        if (tok[0] == '=') {
            a[na] = (void*)(ULONG_PTR)_strtoui64(tok + 1, nullptr, 16);
        } else if ((tok[0] == 'f' || tok[0] == 'F') && na == 3) {
            f4 = (float)atof(tok + 1);
            use_f4 = true;
        } else {
            unsigned fid = (unsigned)strtoul(tok, nullptr, 16);
            void* form = fid && g_env.form ? g_env.form(fid) : nullptr;
            if (fid && !form) { say("callf: form %08x not found", fid); return; }
            a[na] = form;
        }
        ++na;
    }
    __try {
        void* r;
        if (use_f4)
            r = ((void* (*)(void*, void*, void*, float, void*, void*))fn)(a[0], a[1], a[2], f4, a[4], a[5]);
        else
            r = ((void* (*)(void*, void*, void*, void*, void*, void*))fn)(a[0], a[1], a[2], a[3], a[4], a[5]);
        if (na <= 1)
            say("callf: %llx(%p = %08x) returned %p", va, a[0], id, r);
        else
            say("callf: %llx(%d args: %p %p %p %p%s) returned %p", va, na, a[0], a[1], a[2], a[3],
                use_f4 ? " f4" : "", r);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("callf: %llx(%p): fault %08lx", va, a[0], GetExceptionCode());
    }
}
static void menus() {
    if (!g_env.ui || !g_env.classname) { say("menus: no UI / class lookup in this integrator"); return; }
    __try {
        char* ui = (char*)g_env.ui();
        if (!ui) { say("menus: no UI"); return; }
        char** stack = *(char***)(ui + 0x110);
        unsigned n = *(unsigned*)(ui + 0x120);
        char b[480];
        int k = _snprintf_s(b, _TRUNCATE, "menus: %u open, pauses %u:", n, *(unsigned*)(ui + 0x160));
        for (unsigned i = 0; stack && i < n && i < 32 && k > 0 && k < (int)sizeof b - 40; ++i) {
            const char* c = stack[i] ? g_env.classname(stack[i]) : nullptr;
            int w = _snprintf_s(b + k, sizeof b - k, _TRUNCATE, " %s", c ? c : "?");
            if (w > 0) k += w;
        }
        say("%s", b);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        say("menus: fault");
    }
}
// UI::numPausesGame (+0x160): menus open with the "pauses game" flag (Main Menu, Loading Menu, ...); -1 = unknown
static long read_pauses() {
    if (!g_env.ui) return 0;
    __try {
        char* ui = (char*)g_env.ui();
        return ui ? (long)*(unsigned*)(ui + 0x160) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// ---- DirectInput hooks -----------------------------------------------------------------------------------------
struct DIObj { DWORD ofs, data, time, seq; UINT_PTR app; };   // DIDEVICEOBJECTDATA (x64: 0x18 bytes)
static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
typedef HRESULT(WINAPI* DI8Create_t)(HINSTANCE, DWORD, REFIID, void**, void*);
typedef HRESULT(WINAPI* CreateDevice_t)(void*, REFGUID, void**, void*);
typedef HRESULT(WINAPI* Acquire_t)(void*);
typedef HRESULT(WINAPI* GetState_t)(void*, DWORD, void*);
typedef HRESULT(WINAPI* GetData_t)(void*, DWORD, DIObj*, DWORD*, DWORD);
static DI8Create_t g_di8create;
static CreateDevice_t g_create_device;
static void* volatile g_kbd;
static void* volatile g_mouse;
struct DevVt { void** vt; Acquire_t acquire; GetState_t get_state; GetData_t get_data; };
static DevVt g_vts[4];
static int g_nvts;
static DWORD g_seq = 0x40000000;

static DevVt* vt_of(void* dev) {
    void** vt = *(void***)dev;
    for (int i = 0; i < g_nvts; ++i)
        if (g_vts[i].vt == vt) return &g_vts[i];
    return nullptr;
}
static void patch_slot(void** slot, void* to) {
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = to;
    VirtualProtect(slot, sizeof(void*), old, &old);
}
static void delivered(const char* what, int a, int b) {
    bool mouse = !strncmp(what, "mouse", 5);
    if (InterlockedIncrement(mouse ? &g_delivered_mouse : &g_delivered) > (mouse ? 8 : 64)) return;
    if (mouse) say("delivered %s %d %d", what, a, b);
    else say("delivered %s 0x%02x", what, a);
}

static HRESULT WINAPI dev_acquire(void* self) {
    DevVt* v = vt_of(self);
    HRESULT hr = v ? v->acquire(self) : E_FAIL;
    if (FAILED(hr) && g_started && (self == g_kbd || self == g_mouse)) return S_OK;
    return hr;
}
static HRESULT WINAPI dev_get_state(void* self, DWORD cb, void* data) {
    DevVt* v = vt_of(self);
    HRESULT hr = v ? v->get_state(self, cb, data) : E_FAIL;
    if (!g_started || !data || (self != g_kbd && self != g_mouse)) return hr;
    if (FAILED(hr)) {
        memset(data, 0, cb);
        hr = S_OK;
    }
    unsigned char* d = (unsigned char*)data;
    if (self == g_kbd && cb >= 256) {
        for (int k = 1; k < 256; ++k)
            if (g_key_want[k]) d[k] |= 0x80;
    } else if (self == g_mouse && cb >= 12) {
        LONG dx = InterlockedExchange(&g_mdx, 0), dy = InterlockedExchange(&g_mdy, 0), dz = InterlockedExchange(&g_mdz, 0);
        ((LONG*)d)[0] += dx;
        ((LONG*)d)[1] += dy;
        ((LONG*)d)[2] += dz;
        if (dx || dy) delivered("mouse dx/dy", dx, dy);
        if (dz) delivered("mouse wheel", dz, 0);
        for (DWORD i = 0; i < 8 && 12 + i < cb; ++i)
            if (g_mbtn[i]) d[12 + i] |= 0x80;
    }
    return hr;
}
static HRESULT WINAPI dev_get_data(void* self, DWORD cb, DIObj* buf, DWORD* inout, DWORD flags) {
    DevVt* v = vt_of(self);
    DWORD cap = inout ? *inout : 0;
    HRESULT hr = v ? v->get_data(self, cb, buf, inout, flags) : E_FAIL;
    if (!g_started || self != g_kbd || !inout) return hr;
    if (FAILED(hr)) {
        *inout = 0;
        hr = S_OK;
    }
    if (!buf || (flags & 1 /* DIGDD_PEEK */) || cb < sizeof(DIObj)) return hr;
    DWORD n = *inout;
    for (int k = 1; k < 256 && n < cap; ++k) {
        unsigned char want = g_key_want[k] ? 1 : 0;
        if (want == g_key_told[k]) continue;
        DIObj* o = (DIObj*)((char*)buf + (size_t)n * cb);
        memset(o, 0, cb);
        o->ofs = (DWORD)k;
        o->data = want ? 0x80 : 0;
        o->time = GetTickCount();
        o->seq = ++g_seq;
        g_key_told[k] = want;
        ++n;
        delivered(want ? "key down" : "key up", k, 0);
    }
    *inout = n;
    return hr;
}
static void hook_device(void* dev, const char* what) {
    void** vt = *(void***)dev;
    if (!vt_of(dev) && g_nvts < 4) {
        DevVt& d = g_vts[g_nvts];
        d.vt = vt;
        d.acquire = (Acquire_t)vt[7];
        d.get_state = (GetState_t)vt[9];
        d.get_data = (GetData_t)vt[10];
        ++g_nvts;   // published before the slots point at the wrappers
        patch_slot(&vt[7], (void*)dev_acquire);
        patch_slot(&vt[9], (void*)dev_get_state);
        patch_slot(&vt[10], (void*)dev_get_data);
    }
    say("%s device %p hooked (vtable %p)", what, dev, (void*)vt);
}
static HRESULT WINAPI di_create_device(void* di, REFGUID guid, void** out, void* outer) {
    HRESULT hr = g_create_device(di, guid, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        if (IsEqualGUID(guid, kSysKeyboard)) { g_kbd = *out; hook_device(*out, "keyboard"); }
        else if (IsEqualGUID(guid, kSysMouse)) { g_mouse = *out; hook_device(*out, "mouse"); }
    }
    return hr;
}
static HRESULT WINAPI di8_create(HINSTANCE inst, DWORD ver, REFIID iid, void** out, void* outer) {
    HRESULT hr = g_di8create(inst, ver, iid, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        void** vt = *(void***)*out;
        if (vt[3] != (void*)di_create_device) {
            if (!g_create_device) g_create_device = (CreateDevice_t)vt[3];
            patch_slot(&vt[3], (void*)di_create_device);
        }
        say("DirectInput8Create -> %p: CreateDevice hooked", *out);
    }
    return hr;
}

// ---- XInput hooks ----------------------------------------------------------------------------------------------
typedef DWORD(WINAPI* XGetState_t)(DWORD, void*);
typedef DWORD(WINAPI* XGetCaps_t)(DWORD, DWORD, void*);
static XGetState_t g_xget_state;
static XGetCaps_t g_xget_caps;
#pragma pack(push, 1)
struct XPad { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
#pragma pack(pop)
static void fill_pad(XPad* g) {
    g->buttons = (WORD)g_pad_buttons;
    g->lt = (BYTE)g_pad_lt;
    g->rt = (BYTE)g_pad_rt;
    g->lx = (SHORT)g_pad_lx;
    g->ly = (SHORT)g_pad_ly;
    g->rx = (SHORT)g_pad_rx;
    g->ry = (SHORT)g_pad_ry;
}
static DWORD WINAPI x_get_state(DWORD idx, void* st) {
    if (g_pad_on && idx == 0 && st) {
        *(DWORD*)st = (DWORD)g_pad_packet;
        fill_pad((XPad*)((char*)st + 4));
        return ERROR_SUCCESS;
    }
    return g_xget_state ? g_xget_state(idx, st) : ERROR_DEVICE_NOT_CONNECTED;
}
static DWORD WINAPI x_get_caps(DWORD idx, DWORD flags, void* caps) {
    if (g_pad_on && idx == 0 && caps) {
        memset(caps, 0, 20);   // XINPUT_CAPABILITIES
        ((BYTE*)caps)[0] = 1;  // XINPUT_DEVTYPE_GAMEPAD
        ((BYTE*)caps)[1] = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
        XPad full = {0xF3FF, 255, 255, -1, -1, -1, -1};
        memcpy((char*)caps + 4, &full, sizeof full);
        return ERROR_SUCCESS;
    }
    return g_xget_caps ? g_xget_caps(idx, flags, caps) : ERROR_DEVICE_NOT_CONNECTED;
}

// ---- main-module IAT (by name or by ordinal) -------------------------------------------------------------------
static void** iat_find(const char* dll_prefix, const char* name, WORD ordinal) {
    char* base = (char*)GetModuleHandleA(nullptr);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress) return nullptr;
    size_t pl = strlen(dll_prefix);
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); d->Name; ++d) {
        if (_strnicmp(base + d->Name, dll_prefix, pl)) continue;
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                if (ordinal && IMAGE_ORDINAL(names->u1.Ordinal) == ordinal) return (void**)&slots->u1.Function;
            } else if (name && !strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, name)) {
                return (void**)&slots->u1.Function;
            }
        }
    }
    return nullptr;
}
static bool iat_hook(const char* dll_prefix, const char* name, WORD ordinal, void* to, void** orig) {
    void** s = iat_find(dll_prefix, name, ordinal);
    if (!s) return false;
    if (*s == to) return true;
    *orig = *s;
    patch_slot(s, to);
    return true;
}

// ---- the driver thread -----------------------------------------------------------------------------------------
struct Pending { DWORD at; int kind, a; };   // timed releases of `tap`: kind 0 key, 1 mouse button, 2 pad button
static Pending g_pend[64];
static int g_npend;
struct Glide { DWORD t0, dur; int dx, dy, sent_x, sent_y; bool on; };
static Glide g_glide[8];
static PlayerInfo g_last_pos;
static bool g_have_last;

static void tick() {
    DWORD now = GetTickCount();
    for (int i = 0; i < g_npend;) {
        if ((LONG)(now - g_pend[i].at) >= 0) {
            if (g_pend[i].kind == 0) InterlockedExchange(&g_key_want[g_pend[i].a], 0);
            else if (g_pend[i].kind == 1) InterlockedExchange(&g_mbtn[g_pend[i].a], 0);
            else { InterlockedAnd(&g_pad_buttons, ~g_pend[i].a); InterlockedIncrement(&g_pad_packet); }
            g_pend[i] = g_pend[--g_npend];
        } else {
            ++i;
        }
    }
    for (Glide& g : g_glide) {
        if (!g.on) continue;
        DWORD el = now - g.t0;
        double f = el >= g.dur ? 1.0 : (double)el / g.dur;
        int tx = (int)lround(g.dx * f), ty = (int)lround(g.dy * f);
        InterlockedExchangeAdd(&g_mdx, tx - g.sent_x);
        InterlockedExchangeAdd(&g_mdy, ty - g.sent_y);
        g.sent_x = tx;
        g.sent_y = ty;
        if (f >= 1.0) g.on = false;
    }
}
static void sleep_until(DWORD at) {
    for (;;) {
        tick();
        LONG left = (LONG)(at - GetTickCount());
        if (left <= 0) return;
        Sleep(left < 5 ? (DWORD)left : 5);
    }
}
static void add_pending(DWORD at, int kind, int a) {
    if (g_npend < 64) g_pend[g_npend++] = {at, kind, a};
}
static void log_pos(const char* label) {
    PlayerInfo pi;
    if (!read_player(&pi)) {
        say("pos %s: no player (%p)", label, pi.p);
        return;
    }
    char extra[128] = "";
    if (g_have_last) {
        double dx = pi.x - g_last_pos.x, dy = pi.y - g_last_pos.y, dz = pi.z - g_last_pos.z;
        double dyaw = (pi.yaw - g_last_pos.yaw) * 57.29577951308232;
        while (dyaw > 180) dyaw -= 360;
        while (dyaw < -180) dyaw += 360;
        _snprintf_s(extra, _TRUNCATE, " | moved %.1f units (dx %.1f dy %.1f dz %.1f), yaw %+.1f deg",
                    sqrt(dx * dx + dy * dy + dz * dz), dx, dy, dz, dyaw);
    }
    say("pos %s: player %p x=%.2f y=%.2f z=%.2f yaw=%.2f deg cell=%p 3d=%p pausing-menus=%ld%s", label, pi.p, pi.x,
        pi.y, pi.z, pi.yaw * 57.29577951308232, pi.cell, pi.loaded, read_pauses(), extra);
    g_last_pos = pi;
    g_have_last = true;
}
static void release_all() {
    for (int k = 0; k < 256; ++k) InterlockedExchange(&g_key_want[k], 0);
    for (int i = 0; i < 8; ++i) InterlockedExchange(&g_mbtn[i], 0);
    InterlockedExchange(&g_pad_buttons, 0);
    g_pad_lt = g_pad_rt = g_pad_lx = g_pad_ly = g_pad_rx = g_pad_ry = 0;
    InterlockedIncrement(&g_pad_packet);
    g_npend = 0;
}
static const char* act_name(int a) { return a == ACT_DOWN ? "down" : a == ACT_UP ? "up" : "tap"; }

// Integrator: call from the game's MAIN thread at the top of its message loop (PeekMessageA), where no frame, job
// list or renderer lock is active. Runs a `console` command handed over by the driver: ExecuteCommand queues its
// script, console_flush runs the queue right here.
static void main_poll() {
    g_mt_poll_tick = GetTickCount64();
    if (InterlockedCompareExchange(&g_mt_state, 2, 1) != 1) return;
    ULONGLONG t0 = GetTickCount64();
    if (g_mt_text[0] == 1) {   // `gfx` handed over by the driver
        gfxget(g_mt_text + 1);
    } else if (g_mt_text[0] == 2) {   // `callf` handed over by the driver
        callf(g_mt_text + 1);
    } else {
        if (g_env.console) g_env.console(g_mt_text);
        if (g_env.console_flush) g_env.console_flush();
        say("console: ran on the main thread in %llu ms", GetTickCount64() - t0);
    }
    InterlockedExchange(&g_mt_state, 3);
    if (g_mt_done) SetEvent(g_mt_done);
}
static void run_console(const char* text) {
    bool mt = g_env.console_flush && g_mt_done && g_mt_poll_tick && GetTickCount64() - g_mt_poll_tick < 3000;
    if (!mt) {   // no message-loop poll (yet, or the main thread is stuck): the old path
        if (g_env.console_flush && g_mt_poll_tick) say("console: no main-thread poll for %llu ms: queued the old way",
                                                    GetTickCount64() - g_mt_poll_tick);
        if (g_env.console) g_env.console(text);
        return;
    }
    for (int i = 0; i < 1200 && g_mt_state == 2; ++i) Sleep(50);   // the previous command still runs
    if (g_mt_state == 2) { say("console: main thread still in the previous command: \"%s\" dropped", text); return; }
    strncpy_s(g_mt_text, text, _TRUNCATE);
    ResetEvent(g_mt_done);
    InterlockedExchange(&g_mt_state, 1);
    if (WaitForSingleObject(g_mt_done, 10000) == WAIT_OBJECT_0) {
        InterlockedExchange(&g_mt_state, 0);
        return;
    }
    if (InterlockedCompareExchange(&g_mt_state, 0, 1) == 1)
        say("console: the main thread did not take \"%s\" within 10 s (frozen?): dropped", text);
    else
        say("console: \"%s\" still running on the main thread after 10 s", text);
}
static DWORD WINAPI driver(void*) {
    WaitForSingleObject(g_start_ev, INFINITE);
    DWORD anchor = GetTickCount();
    say("timeline started (%d commands)", g_ncmds);
    for (int i = 0; i < g_ncmds; ++i) {
        const Cmd& c = g_cmds[i];
        sleep_until(anchor + c.ms);
        DWORD now = GetTickCount();
        switch (c.op) {
        case OP_KEY:
            say("t+%lu key 0x%02x %s", now - anchor, c.a, act_name(c.b));
            InterlockedExchange(&g_key_want[c.a], c.b != ACT_UP);
            if (c.b == ACT_TAP) add_pending(now + (DWORD)c.c, 0, c.a);
            break;
        case OP_MBTN:
            say("t+%lu mouse_button %d %s", now - anchor, c.a, act_name(c.b));
            InterlockedExchange(&g_mbtn[c.a], c.b != ACT_UP);
            if (c.b == ACT_TAP) add_pending(now + (DWORD)c.c, 1, c.a);
            break;
        case OP_MOUSE:
            say("t+%lu mouse %d %d over %d ms", now - anchor, c.a, c.b, c.c);
            if (c.c <= 0) {
                InterlockedExchangeAdd(&g_mdx, c.a);
                InterlockedExchangeAdd(&g_mdy, c.b);
            } else {
                for (Glide& g : g_glide)
                    if (!g.on) { g = {now, (DWORD)c.c, c.a, c.b, 0, 0, true}; break; }
            }
            break;
        case OP_WHEEL:
            say("t+%lu wheel %d", now - anchor, c.a);
            InterlockedExchangeAdd(&g_mdz, c.a);
            break;
        case OP_PCONN:
            say("t+%lu pad %s", now - anchor, c.a ? "connect" : "disconnect");
            InterlockedExchange(&g_pad_on, c.a);
            break;
        case OP_PSTICK:
        case OP_PTRIG:
        case OP_PBTN:
            if (!g_pad_on) { InterlockedExchange(&g_pad_on, 1); say("pad connected (first pad command)"); }
            if (c.op == OP_PSTICK) {
                say("t+%lu pad stick %c %d %d", now - anchor, c.a ? 'r' : 'l', c.b, c.c);
                if (c.a) { g_pad_rx = c.b; g_pad_ry = c.c; } else { g_pad_lx = c.b; g_pad_ly = c.c; }
            } else if (c.op == OP_PTRIG) {
                say("t+%lu pad trigger %c %d", now - anchor, c.a ? 'r' : 'l', c.b);
                if (c.a) g_pad_rt = c.b; else g_pad_lt = c.b;
            } else {
                say("t+%lu pad button 0x%04x %s", now - anchor, c.a, act_name(c.b));
                if (c.b == ACT_UP) InterlockedAnd(&g_pad_buttons, ~c.a);
                else InterlockedOr(&g_pad_buttons, c.a);
                if (c.b == ACT_TAP) add_pending(now + (DWORD)c.c, 2, c.a);
            }
            InterlockedIncrement(&g_pad_packet);
            break;
        case OP_CONSOLE:
            say("t+%lu console \"%s\"", now - anchor, c.text);
            run_console(c.text);
            break;
        case OP_TYPE: {
            // Scaleform text input (the console line, name entry) reads WM_CHAR from the game window's message loop;
            // the DirectInput key hook above does not produce characters. The window lives on this process's desktop
            // (the private one in headless runs), so FindWindow finds ours.
            HWND w = FindWindowA("Skyrim Special Edition", nullptr);
            say("t+%lu type \"%s\"%s", now - anchor, c.text, w ? "" : " (no game window)");
            for (const char* p = c.text; w && *p; ++p) {
                PostMessageA(w, WM_CHAR, (WPARAM)(unsigned char)*p, 1);
                Sleep(60);
            }
            break;
        }
        case OP_POS:
            log_pos(c.text[0] ? c.text : "-");
            break;
        case OP_LOG:
            say("t+%lu log %s", now - anchor, c.text);
            break;
        case OP_SHOT:
            say("t+%lu shot %s", now - anchor, c.text);
            if (g_env.shot) g_env.shot(c.text);
            else say("shot: not supported by this integrator");
            break;
        case OP_RELEASE:
            say("t+%lu release_all", now - anchor);
            release_all();
            break;
        case OP_DUMP3D:
            say("t+%lu dump3d %08x depth %d", now - anchor, (unsigned)c.a, c.b);
            dump3d((unsigned)c.a, c.b, c.c != 0);
            break;
        case OP_DUMPCC:
            say("t+%lu dumpcc %08x", now - anchor, (unsigned)c.a);
            dumpcc((unsigned)c.a);
            break;
        case OP_DUMPRB:
            say("t+%lu dumprb %08x", now - anchor, (unsigned)c.a);
            dumprb((unsigned)c.a);
            break;
        case OP_DUMPFACE:
            say("t+%lu dumpface %08x", now - anchor, (unsigned)c.a);
            dumpface((unsigned)c.a);
            break;
        case OP_DUMPAI:
            say("t+%lu dumpai %08x", now - anchor, (unsigned)c.a);
            dumpai((unsigned)c.a);
            break;
        case OP_PEEKF:
            say("t+%lu peekf %s", now - anchor, c.text);
            peekf(c.text);
            break;
        case OP_PEEK:
            say("t+%lu peek %08x +%x %d", now - anchor, (unsigned)c.a, (unsigned)c.b, c.c);
            peek((unsigned)c.a, (unsigned)c.b, c.c);
            break;
        case OP_GFX: {
            say("t+%lu gfx %s", now - anchor, c.text);
            bool mt = g_env.console_flush && g_mt_done && g_mt_poll_tick && GetTickCount64() - g_mt_poll_tick < 3000;
            if (mt) {
                char b[200];
                b[0] = 1;
                strncpy_s(b + 1, sizeof b - 1, c.text, _TRUNCATE);
                run_console(b);
            } else {
                gfxget(c.text);   // no main-thread poll: read from the driver thread
            }
            break;
        }
        case OP_CALLF: {
            say("t+%lu callf %s", now - anchor, c.text);
            bool mt = g_env.console_flush && g_mt_done && g_mt_poll_tick && GetTickCount64() - g_mt_poll_tick < 3000;
            if (mt) {
                char b[200];
                b[0] = 2;
                strncpy_s(b + 1, sizeof b - 1, c.text, _TRUNCATE);
                run_console(b);
            } else {
                callf(c.text);   // no main-thread poll: call from the driver thread
            }
            break;
        }
        case OP_MENUS:
            menus();
            break;
        case OP_REC:
            say("t+%lu rec %s fps %d scale %d flags %d", now - anchor, c.text, c.a, c.b, c.c);
            reccap::set_log(g_env.log);
            reccap::start(c.text, c.a, c.b, c.c);
            break;
        case OP_RECSTOP:
            say("t+%lu rec_stop", now - anchor);
            reccap::stop();
            break;
        case OP_STACKS:
            say("t+%lu stacks", now - anchor);
            if (g_env.stacks) g_env.stacks();
            else say("stacks: not supported by this integrator");
            break;
        case OP_WAIT: {
            say("t+%lu wait_ingame (timeout %d ms)", now - anchor, c.a);
            DWORD t0 = GetTickCount(), ok_since = 0;
            bool ok = false;
            int last_state = -1;
            while (GetTickCount() - t0 < (DWORD)c.a) {
                PlayerInfo pi;
                bool cell = read_player(&pi) && pi.cell && pi.loaded;
                long pauses = read_pauses();
                int state = (cell ? 1 : 0) | (pauses == 0 ? 2 : 0);
                if (state != last_state) {
                    say("wait_ingame: +%lu ms cell+3d %s, pausing menus %ld", GetTickCount() - t0, cell ? "yes" : "no",
                        pauses);
                    last_state = state;
                }
                bool in = state == 3;
                if (in && !ok_since) ok_since = GetTickCount();
                if (!in) ok_since = 0;
                if (in && GetTickCount() - ok_since >= 2000) { ok = true; break; }
                sleep_until(GetTickCount() + 50);
            }
            anchor = GetTickCount();
            say("wait_ingame %s after %lu ms; anchor reset", ok ? "done" : "TIMED OUT", anchor - t0);
            break;
        }
        case OP_EXIT:
            say("t+%lu exit %d", now - anchor, c.a);
            reccap::stop();   // no-op unless recording
            if (g_env.exit_process) g_env.exit_process(c.a);
            break;
        }
    }
    say("timeline finished; scripted input stays as left (keys still held stay held)");
    for (;;) sleep_until(GetTickCount() + 1000);   // keep gliding / tap releases alive
}

// ---- integration -----------------------------------------------------------------------------------------------
// Parse the script (file contents) and hook the main module's imports. Call before the game creates its input
// devices (WinMain entry or earlier). Returns false when nothing could be set up.
static bool install(const char* path, const Env& env) {
    g_env = env;
    if (!g_mt_done) g_mt_done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) {
        say("cannot open script %s", path);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* src = (char*)calloc((size_t)sz + 1, 1);
    size_t got = fread(src, 1, (size_t)sz, f);
    src[got] = 0;
    fclose(f);
    say("script %s (%ld bytes)", path, sz);
    parse(src);
    free(src);
    bool di = iat_hook("dinput8", "DirectInput8Create", 0, (void*)di8_create, (void**)&g_di8create);
    // retail: xinput1_3 by ordinal (2 = XInputGetState, 4 = XInputGetCapabilities); a by-name import also works
    bool xs = iat_hook("xinput", "XInputGetState", 2, (void*)x_get_state, (void**)&g_xget_state);
    // capabilities only together with GetState: a pad reported as connected must also be readable
    bool xc = xs && iat_hook("xinput", "XInputGetCapabilities", 4, (void*)x_get_caps, (void**)&g_xget_caps);
    say("hooks: DirectInput8Create %s, XInputGetState %s, XInputGetCapabilities %s", di ? "ok" : "NOT imported",
         xs ? "ok" : "NOT imported", xc ? "ok" : "NOT imported");
    g_start_ev = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    HANDLE th = CreateThread(nullptr, 0, driver, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
    return di || xs;
}
// The timeline's zero point (the integrator's "main menu is up"); safe to call more than once.
static void start() {
    if (!g_start_ev || InterlockedExchange(&g_started, 1)) return;
    SetEvent(g_start_ev);
}
static bool pending() { return g_start_ev && !g_started; }
static bool uses_shot() { return g_uses_shot; }

}  // namespace inputscript
