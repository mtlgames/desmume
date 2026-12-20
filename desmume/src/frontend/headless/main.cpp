/*
	desmume-headless: run an NDS ROM in the DeSmuME core with no window, display, sound, input devices or frame
	limiter: one thread emulates; the native driver draws only the frames it shoots or saves.

	  desmume-headless ROM --out DIR [--saves DIR] [--timeout S] [--interp]
	      [--route FILE] [--frames N] [--shot-every N] [--shots 120,600] [--state-in S] [--state-out S]
	      [--state-every N] [--mash N] [--mash-hold N] [--mash-key K]
	  desmume-headless ROM --out DIR --lua SCRIPT [--saves DIR] [--timeout S] [--interp]

	Native driver (no --lua): the same run as translate-retro-game's desmume_lib.lua driver, frame for frame: route
	lines "N keys" ("-" = none, "a+start", "t128,96" touches the bottom screen), DIR/fNNNNNN.png shots (both screens
	stacked, 256x384), DIR/final.png, DIR/sNNNNNN.dst states, DIR/log.txt "final frame N". Stops at --frames, else
	when the route ends.
	--lua: the script drives everything (DeSmuME's Lua API; gui.savepng writes shots) and ends the run with os.exit.
	Settings are the Windows frontend's defaults with an empty ini (SoftRasterizer, advanced SPU and timing, JIT unless
	--interp). Battery saves go to --saves (default DIR). Exit: 0 ok, 2 error, 124 timeout.

	This file is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
	License as published by the Free Software Foundation, either version 2 of the License, or (at your option) any
	later version.
*/

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <set>
#include <deque>
#include <algorithm>
#include <thread>
#include <chrono>

#include "../../NDSSystem.h"
#include "../../GPU.h"
#include "../../SPU.h"
#include "../../render3D.h"
#include "../../rasterize.h"
#include "../../saves.h"
#include "../../path.h"
#include "../../slot1.h"
#include "../../slot2.h"
#include "../../firmware.h"
#include "../../lua-engine.h"
#include "../../utils/colorspacehandler/colorspacehandler.h"
#include "formats/rpng.h"

extern char IniName[MAX_PATH]; // winutil.cpp; the core's path code reads its settings from it
extern wchar_t IniNameW[MAX_PATH];
volatile bool execute = true; // the core's run flag (armInnerLoop); a frontend owns it

SoundInterface_struct *SNDCoreList[] = { &SNDDummy, &SNDDummy, NULL };
GPU3DInterface *core3DList[] = { &gpu3DNull, &gpu3DRasterize, NULL };

static void fail(const char *msg, const char *arg = "")
{
	printf("error: %s%s\n", msg, arg);
	fflush(stdout);
	_exit(2);
}

// Both screens stacked, as the Windows frontend's display path converts them and gui.savepng writes them.
// screen: 0 both, -1 top, 1 bottom. Also used by lua-engine.cpp (gui.savepng) in this build.
bool qaSavePng(const char *path, int screen)
{
	const NDSDisplayInfo &di = GPU->GetDisplayInfo();
	const size_t w = di.customWidth, h = di.customHeight, pix = w * h;
	std::vector<u32> rgba(pix * 2);
	if (di.colorFormat == NDSColorFormat_BGR555_Rev)
		ColorspaceConvertBuffer555xTo8888Opaque<true, false, BESwapNone>((u16 *)di.masterCustomBuffer, &rgba[0], pix * 2);
	else
		ColorspaceConvertBuffer888xTo8888Opaque<true, false>((u32 *)di.masterCustomBuffer, &rgba[0], pix * 2);
	ColorspaceApplyIntensityToBuffer32<false, false>(&rgba[0], pix, di.backlightIntensity[NDSDisplayID_Main]);
	ColorspaceApplyIntensityToBuffer32<false, false>(&rgba[pix], pix, di.backlightIntensity[NDSDisplayID_Touch]);
	const size_t y0 = screen > 0 ? h : 0, y1 = screen < 0 ? h : h * 2;
	std::vector<u8> bgr(w * (y1 - y0) * 3);
	u8 *dst = &bgr[0];
	for (size_t y = y0; y < y1; y++)
		for (size_t x = 0; x < w; x++)
		{
			const u8 *p = (const u8 *)&rgba[y * w + x];
			*dst++ = p[0]; *dst++ = p[1]; *dst++ = p[2];
		}
	return rpng_save_image_bgr24(path, &bgr[0], (unsigned)w, (unsigned)(y1 - y0), (unsigned)(w * 3));
}

// Route step input, as desmume_lib.lua's parse(): keys by joypad.set name, optional touch.
static const char *kButtonNames[14] = { "debug", "R", "L", "X", "Y", "A", "B", "start", "select", "up", "down", "left",
                                        "right", "lid" }; // UserButtons.array order (lua-engine.cpp button_mappings)
struct Pad
{
	bool keys[14] = {};
	bool touch = false;
	int x = 0, y = 0;
};

static Pad parsePad(const std::string &spec)
{
	Pad p;
	if (spec == "-")
		return p;
	size_t start = 0;
	while (start <= spec.size())
	{
		size_t end = spec.find('+', start);
		if (end == std::string::npos)
			end = spec.size();
		std::string name = spec.substr(start, end - start);
		start = end + 1;
		if (name.empty())
			continue;
		int x, y;
		char extra;
		if (name[0] == 't' && sscanf(name.c_str() + 1, "%d,%d%c", &x, &y, &extra) == 2 && x >= 0 && y >= 0)
		{
			p.touch = true, p.x = x, p.y = y;
			continue;
		}
		for (char &c : name)
			c = (char)tolower((unsigned char)c);
		static const char *lower[14] = { "", "r", "l", "x", "y", "a", "b", "start", "select", "up", "down", "left", "right", "lid" };
		int i = 1;
		while (i < 14 && name != lower[i])
			i++;
		if (i == 14)
			fail("unknown NDS key: ", name.c_str());
		p.keys[i] = true;
	}
	return p;
}

static int touchValue(int v, int max) // lua-engine.cpp toTouchValue
{
	v = v < 0 ? 0 : (v > max - 1 ? max - 1 : v);
	return (v << 4) & 0x0FF0;
}

// One frame, the order of the Windows frontend's StepRunLoop_Core. pad == NULL: Lua drives the input.
static void runFrame(const Pad *pad)
{
	NDS_beginProcessingInput();
	if (pad)
	{
		UserInput &in = NDS_getProcessingUserInput();
		for (int i = 1; i < 14; i++)
			in.buttons.array[i] = pad->keys[i];
		if (pad->touch)
		{
			in.touch.touchX = touchValue(pad->x, 256);
			in.touch.touchY = touchValue(pad->y, 192);
		}
		in.touch.isTouch = pad->touch;
	}
	else
		CallRegisteredLuaFunctions(LUACALL_BEFOREEMULATION);
	NDS_endProcessingInput();
	NDS_exec<false>();
	SPU_Emulate_user();
	if (!pad)
		CallRegisteredLuaFunctions(LUACALL_AFTEREMULATION);
}

static void luaPrint(int, const char *s)
{
	fputs(s, stdout);
	fflush(stdout);
}

static void luaStopped(int, bool ok)
{
	if (!ok)
		fail("the Lua script stopped with an error");
}

struct Step
{
	int frames;
	Pad pad;
};

static std::deque<Step> readRoute(const std::string &path)
{
	std::deque<Step> q;
	FILE *f = fopen(path.c_str(), "r");
	if (!f)
		fail("cannot read route ", path.c_str());
	char line[4096];
	while (fgets(line, sizeof line, f))
	{
		std::string l(line);
		l = l.substr(0, l.find('#'));
		size_t a = l.find_first_not_of(" \t\r\n"), b = l.find_last_not_of(" \t\r\n");
		if (a == std::string::npos)
			continue;
		l = l.substr(a, b - a + 1);
		char spec[4096];
		int n, used = 0;
		if (sscanf(l.c_str(), "%d %4095s%n", &n, spec, &used) != 2 || used != (int)l.size() || !isdigit((unsigned char)l[0]))
			fail("bad route line: ", line);
		q.push_back({ n, parsePad(spec) });
	}
	fclose(f);
	return q;
}

int main(int argc, char **argv)
{
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	if (argc < 2 || argv[1][0] == '-')
		fail("usage: desmume-headless ROM --out DIR [options] (see the top of frontend/headless/main.cpp)");
	std::string rom = argv[1], out, saves, route, shots, stateIn, stateOut, lua, mashKey = "a";
	long long frames = 0, shotEvery = 0, stateEvery = 0, mash = 0, mashHold = 6, timeout = 0;
	bool interp = false;
	for (int i = 2; i < argc; i++)
	{
		std::string k = argv[i];
		if (k == "--interp")
		{
			interp = true;
			continue;
		}
		if (i + 1 >= argc)
			fail("missing value for ", k.c_str());
		const char *v = argv[++i];
		if (k == "--out") out = v;
		else if (k == "--saves") saves = v;
		else if (k == "--route") route = v;
		else if (k == "--shots") shots = v;
		else if (k == "--state-in") stateIn = v;
		else if (k == "--state-out") stateOut = v;
		else if (k == "--lua") lua = v;
		else if (k == "--mash-key") mashKey = v;
		else if (k == "--frames") frames = atoll(v);
		else if (k == "--shot-every") shotEvery = atoll(v);
		else if (k == "--state-every") stateEvery = atoll(v);
		else if (k == "--mash") mash = atoll(v);
		else if (k == "--mash-hold") mashHold = atoll(v);
		else if (k == "--timeout") timeout = atoll(v);
		else fail("unknown option ", k.c_str());
	}
	if (out.empty())
		fail("give --out DIR");
	if (lua.empty() && route.empty() && !frames)
		fail("give --route, --frames or --lua");
	if (saves.empty())
		saves = out;
	char full[MAX_PATH]; // PathInfo resolves a relative battery folder against the exe's, not the working dir
	if (_fullpath(full, saves.c_str(), MAX_PATH))
		saves = full;
	if (timeout > 0)
		std::thread([timeout] {
			std::this_thread::sleep_for(std::chrono::seconds(timeout));
			printf("timeout after %lld s\n", timeout);
			fflush(stdout);
			_exit(124);
		}).detach();

	// The Windows frontend's settings with an empty ini (frontend/windows/main.cpp _main), so runs match it.
	CommonSettings.num_cores = 1; // rendering threads only; the frames come out the same
	CommonSettings.loadToMemory = false;
	CommonSettings.micMode = MicMode_InternalNoise;
	CommonSettings.spu_advanced = true;
	CommonSettings.advanced_timing = true;
	CommonSettings.gamehacks.en = true;
	CommonSettings.use_jit = !interp;
	CommonSettings.jit_max_block_size = 12;
	CommonSettings.DebugConsole = false;
	CommonSettings.ConsoleType = NDS_CONSOLE_TYPE_FAT;
	CommonSettings.GFX3D_Renderer_TextureScalingFactor = 1;
	CommonSettings.GFX3D_HighResolutionInterpolateColor = true;
	CommonSettings.GFX3D_EdgeMark = true;
	CommonSettings.GFX3D_Fog = true;
	CommonSettings.GFX3D_Texture = true;
	CommonSettings.GFX3D_LineHack = true;
	CommonSettings.GFX3D_TXTHack = false;
	CommonSettings.spuInterpolationMode = SPUInterpolation_Cosine;
	CommonSettings.SPU_sync_mode = 1;
	CommonSettings.SPU_sync_method = 0;

	strcpy(IniName, "desmume-headless.ini.unused"); // never created: every path setting is the default
	wcscpy(IniNameW, L"desmume-headless.ini.unused");
	path.ReadPathSettings();
	NDS_Init();
	GPU->SetCustomFramebufferSize(GPU_FRAMEBUFFER_NATIVE_WIDTH, GPU_FRAMEBUFFER_NATIVE_HEIGHT);
	GPU->SetColorFormat(NDSColorFormat_BGR666_Rev);
	GPU->Change3DRendererByID(RENDERID_SOFTRASTERIZER);
	slot1_Init();
	slot2_Init();
	slot2_Change(NDS_SLOT2_AUTO);
	slot1_Change(NDS_SLOT1_RETAIL_AUTO);
	GPU->ClearWithColor(0xFFFFFF);
	SPU_ChangeSoundCore(SNDCORE_DUMMY, DESMUME_SAMPLE_RATE * 8 / 60);
	SPU_SetVolume(100);

	FirmwareConfig &fw = CommonSettings.fwConfig;
	fw.favoriteColor = 10;
	fw.birthdayMonth = 7;
	fw.birthdayDay = 15;
	fw.language = 1;
	const char *nick = "yopyop";
	fw.nicknameLength = (u8)strlen(nick);
	for (size_t i = 0; i < fw.nicknameLength; i++)
		fw.nickname[i] = nick[i];
	fw.messageLength = (u8)strlen(defaultMessage);
	for (size_t i = 0; i < fw.messageLength; i++)
		fw.message[i] = defaultMessage[i];
	NDS_SetFirmwareMACAddressFromStr(fw, defaultMacAddressStr);

	path.setpath(PathInfo::BATTERY, saves);
	if (NDS_LoadROM(rom.c_str()) <= 0)
		fail("cannot load ROM ", rom.c_str());

	// The Windows frontend starts a --lua script from its message loop, after the first frame: keep that frame, so
	// routes written against it stay frame-exact.
	const Pad none;
	runFrame(&none);
	if (!lua.empty())
	{
		OpenLuaContext(1, luaPrint, NULL, luaStopped);
		RunLuaScriptFile(1, lua.c_str());
		for (;;)
			runFrame(NULL); // the script ends the run with os.exit
	}

	// Native driver: desmume_lib.lua's registerbefore/registerafter, without Lua.
	std::deque<Step> queue;
	if (!route.empty())
		queue = readRoute(route);
	std::set<long long> shotSet;
	for (const char *p = shots.c_str(); *p;)
	{
		shotSet.insert(atoll(p));
		p = strchr(p, ',');
		if (!p)
			break;
		p++;
	}
	std::string dir = out + "/";
	FILE *log = fopen((dir + "log.txt").c_str(), "w");
	if (!log)
		fail("cannot write ", (dir + "log.txt").c_str());
	auto shot = [&](const std::string &name) {
		if (!qaSavePng((dir + name).c_str(), 0))
			fail("cannot write ", (dir + name).c_str());
	};
	auto save = [&](const std::string &file) {
		if (!savestate_save(file.c_str()))
			fail("cannot save state ", file.c_str());
	};
	const Pad mashPad = parsePad(mashKey);
	if (!stateIn.empty())
	{
		runFrame(&none); // the Lua driver loads it at the first frame boundary
		if (!savestate_load(stateIn.c_str()))
			fail("cannot load state ", stateIn.c_str());
	}
	long long last = frames; // the frame of final.png
	for (const Step &s : queue)
		last += frames ? 0 : std::max(1, s.frames); // a step of 0 frames still takes one (the loop below)
	// Frames that are shot or saved; a saved state (STATE_EVERY, the last frame's) also needs the 3D render at the end
	// of its frame, which frame n+1's flag drives (isDrawPending).
	auto needed = [&](long long n) {
		return n == last || n - 1 == last || shotSet.count(n) || (shotEvery > 0 && n % shotEvery == 0) ||
		       (stateEvery > 0 && (n % stateEvery == 0 || (n - 1) % stateEvery == 0));
	};
	Pad cur;
	long long mashAt = LLONG_MIN / 2, mashN = 0;
	char name[32];
	for (long long n = 1;; n++)
	{
		// A skip requested now drops the 3D render at the end of frame n+1 and the 2D of frame n+2 (FrameSkipper):
		// emulation runs the same, only pictures nobody reads are not drawn. Never while capturing: that writes VRAM.
		if (!needed(n + 2) && !GPU->GetEngineMain()->GetIORegisterMap().DISPCAPCNT.CaptureEnable)
			NDS_SkipNextFrame();
		runFrame(&cur);
		if (!queue.empty())
		{
			cur = queue.front().pad;
			if (--queue.front().frames <= 0)
				queue.pop_front();
		}
		else if (mash > 0)
		{
			// gaps cycle MASH..MASH+3: a fixed period can alias with the game's input poll
			if (n - mashAt >= mash + mashN % 4)
				mashAt = n, mashN++;
			cur = n - mashAt < mashHold ? mashPad : none;
		}
		else
			cur = none;
		if ((shotEvery > 0 && n % shotEvery == 0) || shotSet.count(n))
		{
			snprintf(name, sizeof name, "f%06lld.png", n);
			shot(name);
		}
		if (stateEvery > 0 && n % stateEvery == 0)
		{
			snprintf(name, sizeof name, "s%06lld.dst", n);
			save(dir + name);
		}
		if (frames ? n >= frames : queue.empty())
		{
			shot("final.png");
			fprintf(log, "final frame %lld\n", n);
			fclose(log);
			if (!stateOut.empty())
				save(stateOut);
			fflush(stdout);
			_exit(0);
		}
	}
}
