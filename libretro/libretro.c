/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// arqNDS as a libretro core: DS and DSi game cards, and DSiware.

#if !defined(_WIN32)
#define _GNU_SOURCE
#endif

#include "link.h"
#include "script.h"
#include "online.h"
#include "cart.h"
#include "nds.h"
#include "png.h"
#include "dsi.h"
#include "files.h"
#include "libretro.h"
#include "options.h"
#include "patch.h"
#include "spu.h"
#include "video.h"
#include "gpu3d-scene.h"

#ifdef ARQ_NDS_GPU
#include "gfx-gl.h"
#include "gfx-vulkan.h"
#include "gpu/gpu.h"
#endif

#include <file/archive_file.h>
#include <lists/string_list.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#endif

#ifndef ARQ_NDS_VERSION
#define ARQ_NDS_VERSION "1.6.1"
#endif

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static struct NDS* nds;
static bool dsiTitle;

// ---- Options, in Arqulators' layout (docs/OPTIONS.md there). Keys and value strings never change.

static struct retro_core_option_v2_category optionCategories[] = {
	{ "system", "System", "The console: how it is emulated." },
	{ "system_firmware", "System: Firmware", "The owner's details in the console's settings." },
	{ "system_performance", "System: Performance", "Leaving frames undrawn to keep up." },
	{ "video", "Video", "Where the two screens go." },
	{ "audio", "Audio", "How the sound is smoothed." },
	{ "input", "Input", "Touching the bottom screen without a touchscreen." },
	{ "input_touch", "Input: Touch Buttons", "Buttons that touch a chosen place on the bottom screen." },
	{ "link", "Link", "Several players sharing one console." },
	{ "media", "Media and Saves", "The game card's backup chip." },
	{ "advanced", "Advanced", "Lua scripts and the debugger." },
	{ NULL, NULL, NULL },
};

static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_nds_mode", "Mode", NULL,
		"Exact runs both processors through the interpreter, an instruction at a time. Fast runs them as "
		"recompiled code a few hundred cycles at a time: several times faster, and a game that depends on fine "
		"timing between the processors may behave a little differently.",
		NULL, "system", { { "Fast", NULL }, { "Exact", NULL }, { NULL, NULL } }, "Fast" },
	{ "arq_nds_language", "Language", NULL,
		"The language in the console's settings, which most games show their text in. Auto keeps the "
		"firmware's own, except that a DSi title made only for other regions gets its region's language. "
		"Applies on Restart.",
		NULL, "system",
		{ { "auto", "Auto" }, { "japanese", "Japanese" }, { "english", "English" }, { "french", "French" }, { "german", "German" },
			{ "italian", "Italian" }, { "spanish", "Spanish" }, { "chinese", "Chinese" }, { NULL, NULL } },
		"auto" },
	{ "arq_nds_slot2", "GBA Slot", NULL,
		"What is in the GBA slot for DS games. A Rumble Pak shakes the controller when a game that knows it "
		"switches its motor. A GBA Cartridge is the .gba file named as the game, in its folder (with its "
		"save beside it as .gba.sav), for games that read one. The Guitar Grip's frets are L2, L, R and R2. "
		"The Memory Expansion Pak is the web browser's extra memory. The Paddle turns with the left stick or "
		"the mouse. The Piano's keys are a keyboard's Z S X D C V G B H N J M and comma, low C to high C. "
		"Applies on Restart.",
		NULL, "system",
		{ { "empty", "Empty" }, { "rumble", "Rumble Pak" }, { "gba", "GBA Cartridge" }, { "guitar", "Guitar Grip" },
			{ "memory", "Memory Expansion Pak" }, { "paddle", "Paddle" }, { "piano", "Piano" }, { NULL, NULL } },
		"empty" },
	{ "arq_nds_clock", "Clock Start", NULL,
		"Where the console's clock starts when a game loads or restarts: the Host's Time, or Fixed at midnight "
		"on 1 January 2000, so every run sees the same dates and times (for replays and comparing runs). "
		"Either way it then runs with the game, and a game or the console's settings can set it.",
		NULL, "system", { { "host", "Host's Time" }, { "fixed", "Fixed" }, { NULL, NULL } }, "host" },
	{ "arq_nds_console", "Console for DSi-Enhanced Games", NULL,
		"The console a game made for both the DS and the DSi runs on. DS runs it as on a DS. DSi runs it as on "
		"a DSi, with what the game adds there (its cameras, for one); this needs dsi_bios9.bin, dsi_bios7.bin, "
		"dsi_firmware.bin and dsi_nand.bin. DSi-only titles are always on a DSi. Applies when a game loads.",
		NULL, "system", { { "ds", "DS" }, { "dsi", "DSi" }, { NULL, NULL } }, "ds" },
	{ "arq_nds_start", "Start From", NULL,
		"Game starts the game straight away. Console Menu powers the console on as it is, so its health and "
		"safety screen and menu come first, and the game starts from the menu: this needs the console's "
		"bios7.bin, bios9.bin and firmware.bin, and DSi titles and homebrew always start straight away. "
		"Applies on Restart.",
		NULL, "system", { { "game", "Game" }, { "menu", "Console Menu" }, { NULL, NULL } }, "game" },
	{ "arq_nds_nickname", "Nickname", NULL,
		"The owner's name in the console's settings, which some games greet you by or show to other players. "
		"Frontend's takes the frontend's username (in RetroArch, User: Username). Applies on Restart.",
		NULL, "system_firmware", { { "firmware", "Firmware's" }, { "frontend", "Frontend's" }, { NULL, NULL } }, "firmware" },
	{ "arq_nds_color", "Favorite Color", NULL,
		"The owner's favorite color in the console's settings, which some games and menus are drawn in. "
		"Applies on Restart.",
		NULL, "system_firmware", { { "firmware", "Firmware's" }, { "0", "Gray" }, { "1", "Brown" }, { "2", "Red" }, { "3", "Pink" }, { "4", "Orange" }, { "5", "Yellow" }, { "6", "Lime" }, { "7", "Green" }, { "8", "Dark Green" }, { "9", "Sea Green" }, { "10", "Turquoise" }, { "11", "Blue" }, { "12", "Dark Blue" }, { "13", "Purple" }, { "14", "Violet" }, { "15", "Magenta" }, { NULL, NULL } }, "firmware" },
	{ "arq_nds_birthday_month", "Birthday Month", NULL,
		"The month of the owner's birthday in the console's settings, which some games celebrate. Applies on "
		"Restart.",
		NULL, "system_firmware", { { "firmware", "Firmware's" }, { "1", "January" }, { "2", "February" }, { "3", "March" }, { "4", "April" }, { "5", "May" }, { "6", "June" }, { "7", "July" }, { "8", "August" }, { "9", "September" }, { "10", "October" }, { "11", "November" }, { "12", "December" }, { NULL, NULL } }, "firmware" },
	{ "arq_nds_birthday_day", "Birthday Day", NULL,
		"The day of the owner's birthday, with Birthday Month. Applies on Restart.",
		NULL, "system_firmware", { { "firmware", "Firmware's" }, { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL }, { "5", NULL }, { "6", NULL }, { "7", NULL }, { "8", NULL }, { "9", NULL }, { "10", NULL }, { "11", NULL }, { "12", NULL }, { "13", NULL }, { "14", NULL }, { "15", NULL }, { "16", NULL }, { "17", NULL }, { "18", NULL }, { "19", NULL }, { "20", NULL }, { "21", NULL }, { "22", NULL }, { "23", NULL }, { "24", NULL }, { "25", NULL }, { "26", NULL }, { "27", NULL }, { "28", NULL }, { "29", NULL }, { "30", NULL }, { "31", NULL }, { NULL, NULL } }, "firmware" },
	{ "arq_nds_frame_skip", "Frame Skip", NULL,
		"Leaves frames undrawn to keep up: Auto when the sound is about to run short, or this many after each "
		"frame drawn. The game itself runs exactly the same, so netplay and replays are unaffected.",
		NULL, "system_performance", { { "Off", NULL }, { "Auto", NULL }, { "1", NULL }, { "2", NULL }, { "3", NULL }, { NULL, NULL } },
		"Off" },
	{ "arq_nds_late_picture", "One Frame Late", NULL,
		"Faster when drawing is what slows the game down, for one frame more input lag: each picture is finished "
		"while the next frame runs. Software renderer only. The game itself runs exactly the same.",
		NULL, "system_performance", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_nds_renderer", "Renderer", NULL,
		"Software draws the 3D on the CPU at the console's resolution. Vulkan and OpenGL draw it on the GPU at the "
		"Resolution below, with the 2D at the console's; Auto picks whichever the frontend draws with. A GPU that "
		"can't read back what it draws over leaves it to Software, unless GPU Renderer Mode is Fast. Switching "
		"between Software and the GPU happens at once; which of Vulkan and OpenGL draws is settled when a game "
		"starts, as the frontend makes its context then. Netplay players should all pick the same.",
		NULL, "video", { { "Software", NULL }, { "Auto", NULL }, { "Vulkan", NULL }, { "OpenGL", NULL }, { NULL, NULL } }, "Software" },
	{ "arq_nds_resolution", "Resolution", NULL,
		"How many times the console's resolution the Vulkan and OpenGL renderers draw the 3D at.",
		NULL, "video",
		{ { "1x", NULL }, { "2x", NULL }, { "3x", NULL }, { "4x", NULL }, { "5x", NULL }, { "6x", NULL }, { "7x", NULL }, { "8x", NULL }, { NULL, NULL } },
		"2x" },
	{ "arq_nds_gpu_mode", "GPU Renderer Mode", NULL,
		"For the Vulkan and OpenGL renderers: Exact draws the 3D line by line as the console does, matching the "
		"Software renderer pixel for pixel. Fast draws whole triangles with the GPU's own depth test and "
		"blending, much faster on small GPUs, but polygon edges and texture placement differ slightly and the "
		"console's edge outlines, fog, anti-aliasing and shadows are left out. Fast also runs on GPUs that "
		"can't read back what they draw over. Netplay players should all pick the same.",
		NULL, "video", { { "exact", "Exact" }, { "fast", "Fast" }, { NULL, NULL } }, "exact" },
	{ "arq_nds_anti_aliasing", "3D Anti-Aliasing", NULL,
		"Game smooths the 3D's polygon edges where the game asks for it, as the console does. Off leaves them "
		"stepped, which in the Vulkan and OpenGL renderers' Exact mode lets solid polygons take a much faster "
		"path. Netplay players should all pick the same.",
		NULL, "video", { { "game", "Game" }, { "off", "Off" }, { NULL, NULL } }, "game" },
	{ "arq_nds_texture_upscaling", "Texture Upscaling", NULL,
		"Makes the 3D's textures larger for the Vulkan and OpenGL renderers, so that at a higher resolution "
		"their diagonal edges stay sharp instead of stepped: Scale2x blends nothing and keeps the textures' "
		"own colours (4x is Scale2x twice); xBR smooths edges and curves by blending along them. Off keeps "
		"them as the console has them. Each step costs some speed (on a Snapdragon 865, about a tenth for 2x "
		"and a third for 4x in a 3D-heavy game).",
		NULL, "video", { { "off", "Off" }, { "2x", "2x Scale2x" }, { "4x", "4x Scale2x" }, { "xbr-2x", "2x xBR" }, { "xbr-4x", "4x xBR" }, { NULL, NULL } }, "off" },
	{ "arq_nds_layout", "Screen Layout", NULL,
		"Where the two screens go. Single-screen layouts show the other screen while L2 swaps them. The inset "
		"layouts show one screen large with the other in a corner over it (Inset Screen Size, Opacity and "
		"Corner), and L2 swaps them. Hybrid shows one screen at twice the size with both beside it at the "
		"console's, and L2 swaps which is large. If the frontend stretches the picture to fill the display, "
		"set Picture Shape to the display's shape (4:3, 1:1) so the screens keep theirs.",
		NULL, "video",
		{ { "top-bottom", "Top over Bottom" }, { "bottom-top", "Bottom over Top" }, { "left-right", "Side by Side, Top on the Left" },
			{ "right-left", "Side by Side, Top on the Right" }, { "top", "Top Only" }, { "bottom", "Bottom Only" },
			{ "top-inset", "Top, Bottom Inset" }, { "bottom-inset", "Bottom, Top Inset" },
			{ "top-hybrid", "Hybrid, Top Large" }, { "bottom-hybrid", "Hybrid, Bottom Large" }, { NULL, NULL } },
		"top-bottom" },
	{ "arq_nds_screen_sizes", "Screen Sizes", NULL,
		"For the layouts with one screen over the other or side by side: Even shows both at the same size, or "
		"one screen is shown larger (Large Screen Size) with the other beside it at the console's. L2 swaps the "
		"screens and which is larger.",
		NULL, "video", { { "even", "Even" }, { "top", "Top Screen Larger" }, { "bottom", "Bottom Screen Larger" }, { NULL, NULL } },
		"even" },
	{ "arq_nds_large_size", "Large Screen Size", NULL,
		"How large the large screen is beside the small one, in the inset and hybrid layouts and with a larger "
		"screen in Screen Sizes. The percentage is its share of the two together. At 1.33x and 1.5x the "
		"picture is made larger, so that its pixels stay even, which costs a little speed.",
		NULL, "video",
		{ { "1.33x", "1.33x (57%)" }, { "1.5x", "1.5x (60%)" }, { "2x", "2x (67%)" }, { "3x", "3x (75%)" }, { NULL, NULL } }, "2x" },
	{ "arq_nds_inset_size", "Inset Screen Size", NULL,
		"How large the small screen of the inset layouts is, as a share of the large screen's width. As Large "
		"Screen Size makes the large screen that many times the small one (at 2x, the small one is half).",
		NULL, "video",
		{ { "large-size", "As Large Screen Size" }, { "half", "Half" }, { "third", "A Third" }, { "quarter", "A Quarter" },
			{ "two-thirds", "Two Thirds" }, { "three-quarters", "Three Quarters" }, { NULL, NULL } },
		"large-size" },
	{ "arq_nds_inset_opacity", "Inset Screen Opacity", NULL,
		"How much of the inset layouts' small screen shows over the large one: below 100% the large screen shows "
		"through it. Touches there still go to the small screen when it's the bottom one.",
		NULL, "video", { { "100", "100%" }, { "75", "75%" }, { "50", "50%" }, { "25", "25%" }, { NULL, NULL } }, "100" },
	{ "arq_nds_inset_corner", "Inset Screen Corner", NULL,
		"Which corner of the large screen the inset layouts' small screen sits in.",
		NULL, "video",
		{ { "lower-right", "Lower Right" }, { "lower-left", "Lower Left" }, { "upper-right", "Upper Right" }, { "upper-left", "Upper Left" },
			{ NULL, NULL } },
		"lower-right" },
	{ "arq_nds_gap", "Screen Gap", NULL,
		"Black space between the screens, in the console's pixels. 90 is about the gap on the console itself.",
		NULL, "video", { { "0", NULL }, { "16", NULL }, { "32", NULL }, { "48", NULL }, { "64", NULL }, { "90", NULL }, { NULL, NULL } },
		"0" },
	{ "arq_nds_shape", "Picture Shape", NULL,
		"Black space around the screens to give the picture this shape, so a frontend that fills the display "
		"with it doesn't stretch them: 4:3 for most handhelds, 1:1 for square displays. Free leaves the picture "
		"the shape of the layout.",
		NULL, "video", { { "free", "Free" }, { "4:3", NULL }, { "16:9", NULL }, { "3:2", NULL }, { "1:1", NULL }, { NULL, NULL } }, "free" },
	{ "arq_nds_background", "Background Image", NULL,
		"A picture behind the screens, filling the space around them (Screen Gap, Picture Shape and the larger "
		"layouts leave some): background.png in the arqNDS folder of the frontend's system folder, or "
		"background-LAYOUT.png for one layout, LAYOUT being its name in the options file (such as top-bottom). "
		"It's stretched over the whole picture as shown. With the Vulkan and OpenGL renderers it's drawn at its "
		"own resolution.",
		NULL, "video", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_nds_overlay", "Overlay Image", NULL,
		"A picture over the screens and the space around them, such as a bezel or a frame, where it isn't "
		"transparent: overlay.png in the same folder, or overlay-LAYOUT.png for one layout. It's stretched over "
		"the whole picture as shown. Touches go through it.",
		NULL, "video", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_nds_rotation", "Screen Rotation", NULL,
		"Turns the whole picture, for games held sideways like a book, or a display on its side: Left puts the "
		"top of the layout on the left, Right on the right. Touches and the stick's cursor turn with it; the "
		"buttons stay the console's.",
		NULL, "video", { { "0", "None" }, { "left", "Left" }, { "right", "Right" }, { "180", "Upside Down" }, { NULL, NULL } }, "0" },
	{ "arq_nds_interpolation", "Sound Interpolation", NULL,
		"How sampled sounds are smoothed between their samples. None plays them as the console does, which "
		"can sound gritty at low sample rates; Linear and Cosine soften that, Cubic softens it and keeps more "
		"of the highs, Gaussian is the softest. Square waves and noise stay as they are. Only what is heard "
		"changes; the game plays on the same, so netplay, run-ahead and states aren't affected.",
		NULL, "audio", { { "none", "None" }, { "linear", "Linear" }, { "cosine", "Cosine" }, { "cubic", "Cubic" },
			{ "gaussian", "Gaussian" }, { NULL, NULL } }, "none" },
	{ "arq_nds_cursor", "Stick Cursor", NULL,
		"The right stick moves a cursor over the bottom screen, and R2 or R3 touches where it points. A mouse or "
		"a touchscreen touches too, whatever this is.",
		NULL, "input", { { "enabled", "On" }, { "disabled", "Off" }, { NULL, NULL } }, "enabled" },
	{ "arq_nds_cursor_button", "Cursor Button", NULL,
		"For devices without a right stick: while this button is held, the D-pad moves the cursor over the "
		"bottom screen (faster the longer it's held), A touches where it points and Start closes or opens the "
		"lid as L3 and R3 do. Let go and they're the game's again. The button itself does nothing else while "
		"it's chosen here.",
		NULL, "input", { { NULL, NULL } }, "off" },
	{ "arq_nds_left_stick_dpad", "Left Stick as D-Pad", NULL,
		"The left stick presses the D-pad too, unless it turns the Paddle in the GBA slot. Off: the game ignores "
		"the left stick, except for the Paddle.",
		NULL, "input", { { "enabled", "On" }, { "disabled", "Off" }, { NULL, NULL } }, "enabled" },
	{ "arq_nds_mic", "Microphone", NULL,
		"What the console's microphone hears. Holding L3 blows into it, for games that ask for a breath. Host "
		"Microphone also passes on the frontend's microphone, for games that listen for words or sounds.",
		NULL, "input", { { "button", "L3 Only" }, { "host", "Host Microphone" }, { NULL, NULL } }, "button" },
	{ "arq_nds_camera", "Cameras", NULL,
		"What a DSi's two cameras see: a Test Picture, or the frontend's camera (both cameras see it), for "
		"games played on a DSi that take photos.",
		NULL, "input", { { "test", "Test Picture" }, { "host", "Host Camera" }, { NULL, NULL } }, "test" },
	{ "arq_nds_lid", "Lid Button Combo (L3+R3)", NULL,
		"Press L3 and R3 together to close the console's lid, and again to open it, or hold them to keep it "
		"closed. Most games sleep while it's closed and wake when it opens; the screens are black meanwhile.",
		NULL, "input", { { "toggle", "Toggle" }, { "hold", "Hold" }, { "off", "Off" }, { NULL, NULL } }, "toggle" },
	{ "arq_nds_sunlight", "Sunlight (Solar Sensor)", NULL,
		"The light on the solar sensor of a GBA cartridge that has one, in the GBA slot: the games that read it "
		"(on the DS or the GBA cartridge) count it as sunshine. From 0, dark, to 10, full sun.",
		NULL, "input",
		{ { "0", "0 (Dark)" }, { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL }, { "5", NULL }, { "6", NULL },
			{ "7", NULL }, { "8", NULL }, { "9", NULL }, { "10", "10 (Full Sun)" }, { NULL, NULL } },
		"0" },
	{ "arq_nds_touch_button_1", "Touch Button 1", "Button 1",
		"A button that touches the bottom screen where X and Y say, as a finger would, for a game's button on "
		"the screen. While it is chosen here it touches instead of doing its own job.",
		NULL, "input_touch", { { NULL, NULL } }, "off" },
	{ "arq_nds_touch_button_1_x", "Touch Button 1 X", "Button 1 X",
		"Where Touch Button 1 touches, across the bottom screen: 0 is its left edge, 128 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "128" },
	{ "arq_nds_touch_button_1_y", "Touch Button 1 Y", "Button 1 Y",
		"Where Touch Button 1 touches, down the bottom screen: 0 is its top edge, 96 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "96" },
	{ "arq_nds_touch_button_2", "Touch Button 2", "Button 2",
		"A button that touches the bottom screen where X and Y say, as a finger would, for a game's button on "
		"the screen. While it is chosen here it touches instead of doing its own job.",
		NULL, "input_touch", { { NULL, NULL } }, "off" },
	{ "arq_nds_touch_button_2_x", "Touch Button 2 X", "Button 2 X",
		"Where Touch Button 2 touches, across the bottom screen: 0 is its left edge, 128 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "128" },
	{ "arq_nds_touch_button_2_y", "Touch Button 2 Y", "Button 2 Y",
		"Where Touch Button 2 touches, down the bottom screen: 0 is its top edge, 96 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "96" },
	{ "arq_nds_touch_button_3", "Touch Button 3", "Button 3",
		"A button that touches the bottom screen where X and Y say, as a finger would, for a game's button on "
		"the screen. While it is chosen here it touches instead of doing its own job.",
		NULL, "input_touch", { { NULL, NULL } }, "off" },
	{ "arq_nds_touch_button_3_x", "Touch Button 3 X", "Button 3 X",
		"Where Touch Button 3 touches, across the bottom screen: 0 is its left edge, 128 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "128" },
	{ "arq_nds_touch_button_3_y", "Touch Button 3 Y", "Button 3 Y",
		"Where Touch Button 3 touches, down the bottom screen: 0 is its top edge, 96 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "96" },
	{ "arq_nds_touch_button_4", "Touch Button 4", "Button 4",
		"A button that touches the bottom screen where X and Y say, as a finger would, for a game's button on "
		"the screen. While it is chosen here it touches instead of doing its own job.",
		NULL, "input_touch", { { NULL, NULL } }, "off" },
	{ "arq_nds_touch_button_4_x", "Touch Button 4 X", "Button 4 X",
		"Where Touch Button 4 touches, across the bottom screen: 0 is its left edge, 128 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "128" },
	{ "arq_nds_touch_button_4_y", "Touch Button 4 Y", "Button 4 Y",
		"Where Touch Button 4 touches, down the bottom screen: 0 is its top edge, 96 the middle.",
		NULL, "input_touch", { { NULL, NULL } }, "96" },
	{ "arq_nds_shared_controls", "Shared Controls", NULL,
		"How several players share the one console, as in netplay: Everyone's buttons, sticks and touches all "
		"count, or Off plays player 1's alone.",
		NULL, "link", { { "off", "Off" }, { "everyone", "Everyone" }, { NULL, NULL } }, "off" },
	{ "arq_nds_local_wireless", "Local Wireless", NULL,
		"Consoles that hear each other's wireless, as consoles side by side do: for games' local play and DS "
		"Download Play. Same Machine: copies of arqNDS on this machine with it on, kept exactly in step (one "
		"that pauses holds the others for up to two seconds). Together: a second console beside this one, on "
		"a channel of its own, as Together Console and Together Controls set it (Software renderer; not on "
		"Windows). Network Host and Network Join: copies on other machines, over the network (Join takes the "
		"address in arqNDS link address.txt in the save folder, else the first host on the local network, "
		"waiting up to ten seconds); they keep step loosely, and best on a local network. While it's on, "
		"states can't be loaded, so run-ahead is off.",
		NULL, "link",
		{ { "off", "Off" }, { "on", "Same Machine" }, { "together", "Together" }, { "host", "Network Host" }, { "join", "Network Join" },
			{ NULL, NULL } },
		"off" },
	{ "arq_nds_together_console", "Together Console", NULL,
		"What the second console of Local Wireless Together starts: the same game, or the console's menu, for "
		"DS Download Play from this one. It saves in arqNDS Together in the save folder. Applies when Together "
		"starts.",
		NULL, "link", { { "game", "Same Game" }, { "menu", "Console Menu" }, { NULL, NULL } }, "game" },
	{ "arq_nds_together_controls", "Together Controls", NULL,
		"Which console of Local Wireless Together the controls play: the first, on the left, or the second.",
		NULL, "link", { { "first", "First Console" }, { "second", "Second Console" }, { NULL, NULL } }, "first" },
	{ "arq_nds_online", "Online", NULL,
		"Games' online play through a community server that stands in for Nintendo's Wi-Fi Connection: the "
		"console sees an access point named arqNDS, set up in its connection settings, and reaches the server "
		"through this machine's network. Wiimmfi uses its DNS server; System DNS uses this machine's own, for a "
		"server of your own. Not with Local Wireless. While it's on, states can't be loaded, "
		"so run-ahead is off.",
		NULL, "link", { { "off", "Off" }, { "wiimmfi", "Wiimmfi" }, { "system", "System DNS" }, { NULL, NULL } }, "off" },
	{ "arq_nds_save_chip", "Save Chip", NULL,
		"The game card's backup chip. Auto works it out from how the game uses it, which suits nearly every "
		"game; choose one if a game can't save or says its save is damaged. With Auto a save file already "
		"there gives the chip's size; a chip chosen here takes the file's contents at its own size, so a save "
		"made with the wrong chip comes right by choosing the right one. Applies when a game loads.",
		NULL, "media",
		{ { "auto", "Auto" }, { "eeprom-512", "EEPROM 0.5 KB" }, { "eeprom-8k", "EEPROM 8 KB" }, { "fram-32k", "FRAM 32 KB" },
			{ "eeprom-64k", "EEPROM 64 KB" }, { "flash-256k", "FLASH 256 KB" }, { "flash-512k", "FLASH 512 KB" },
			{ "flash-1m", "FLASH 1 MB" }, { "flash-8m", "FLASH 8 MB" }, { NULL, NULL } },
		"auto" },
	{ "arq_nds_lua", "Lua Script", NULL,
		"Runs the game's Lua script: a file named as the game with .lua, in the save folder. It can read and "
		"write memory, give the input and draw over the screens (with the Software renderer). It loads when this "
		"is turned on or the game starts.",
		NULL, "advanced", { { "off", "Off" }, { "on", "On" }, { NULL, NULL } }, "off" },
	{ "arq_nds_debugger", "Debugger (GDB)", NULL,
		"GDB attaches to the ARM9 at port 3333 of this machine and to the ARM7 at 3334 (target remote :3333), "
		"for breakpoints, watchpoints, stepping, registers and memory. It needs Mode at Exact. While GDB holds "
		"a processor stopped, the whole console waits, the frontend with it.",
		NULL, "advanced", { { "off", "Off" }, { "on", "On" }, { NULL, NULL } }, "off" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};
static struct retro_core_options_v2 options = { optionCategories, optionDefinitions };

static bool fastMode(void) {
	return !optionIs(environ_cb, "arq_nds_mode", "Exact");
}

static int language(void) {
	static const struct OptionChoice choices[] = {
		{ "auto", NDS_LANGUAGE_AUTO }, { "japanese", NDS_LANGUAGE_JAPANESE }, { "english", NDS_LANGUAGE_ENGLISH },
		{ "french", NDS_LANGUAGE_FRENCH }, { "german", NDS_LANGUAGE_GERMAN }, { "italian", NDS_LANGUAGE_ITALIAN },
		{ "spanish", NDS_LANGUAGE_SPANISH }, { "chinese", NDS_LANGUAGE_CHINESE },
	};
	return optionChoice(environ_cb, "arq_nds_language", choices, sizeof(choices) / sizeof(choices[0]), NDS_LANGUAGE_AUTO);
}

// The owner's details for the console's settings: each the firmware's own unless an option gives it.
static struct NdsOwner owner(void) {
	struct NdsOwner o = { .color = -1 };
	const char* username = NULL;
	if (optionIs(environ_cb, "arq_nds_nickname", "frontend") && environ_cb(RETRO_ENVIRONMENT_GET_USERNAME, &username) && username) {
		snprintf(o.name, sizeof(o.name), "%s", username);
	}
	const char* color = optionValue(environ_cb, "arq_nds_color");
	const char* month = optionValue(environ_cb, "arq_nds_birthday_month");
	const char* day = optionValue(environ_cb, "arq_nds_birthday_day");
	o.color = color && strcmp(color, "firmware") ? atoi(color) : -1;
	if (month && day && strcmp(month, "firmware") && strcmp(day, "firmware")) {
		o.month = atoi(month);
		o.day = atoi(day);
	}
	return o;
}

// Frame skipping: the option (0 off, -1 Auto, else frames left undrawn after each drawn), what the
// frontend says of its sound buffer (for Auto), and the frames left undrawn in a row. And whether the
// last frame run was one the frontend shows no one (run-ahead's, netplay's replays), which are left
// undrawn too.
static int frameSkip, skipRun;
static bool soundActive, soundShort, canDupe, lastHidden;
static unsigned soundFull;

static void soundBufferStatus(bool active, unsigned occupancy, bool underrunLikely) {
	soundActive = active;
	soundFull = occupancy;
	soundShort = underrunLikely;
}

static void readFrameSkip(void) {
	const char* value = optionValue(environ_cb, "arq_nds_frame_skip");
	int n = !value || !strcmp(value, "Off") ? 0 : !strcmp(value, "Auto") ? -1 : atoi(value);
	if (n != frameSkip) {
		struct retro_audio_buffer_status_callback status = { n < 0 ? soundBufferStatus : NULL };
		if (!environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &status) && n < 0) {
			n = 0;
		}
		soundActive = false;
		skipRun = 0;
	}
	frameSkip = n;
}

// Whether to leave a frame undrawn after `run` in a row were, for frameSkip.
static bool skipAfter(int run) {
	if (frameSkip < 0) {
		return soundActive && (soundShort || soundFull <= 33) && run < 3;
	}
	return run < frameSkip;
}

// The GBA slot, as the option has it; a GBA cartridge is <game>.gba beside the game.
static bool guitar, paddle, piano;
// Left Stick as D-Pad (on until the option says otherwise).
static bool stickDpad = true;
static char gbaPath[4096];
static char gbaSavePath[4096];

static void insertSlot2(void) {
	guitar = optionIs(environ_cb, "arq_nds_slot2", "guitar");
	paddle = optionIs(environ_cb, "arq_nds_slot2", "paddle");
	piano = optionIs(environ_cb, "arq_nds_slot2", "piano");
	if (optionIs(environ_cb, "arq_nds_slot2", "gba")) {
		size_t size = 0, saveSize = 0;
		uint8_t* rom = gbaPath[0] ? arqReadFile(gbaPath, &size) : NULL;
		uint8_t* save = rom ? arqReadFile(gbaSavePath, &saveSize) : NULL;
		bool const in = rom && ndsSetGbaCart(nds, rom, size, save, saveSize);
		free(rom);
		free(save);
		if (!in) {
			ndsSetSlot2(nds, NDS_SLOT2_EMPTY);
			if (log_cb) {
				log_cb(RETRO_LOG_WARN, "arqNDS: no GBA cartridge at %s\n", gbaPath);
			}
		}
		return;
	}
	ndsSetSlot2(nds, optionIs(environ_cb, "arq_nds_slot2", "rumble") ? NDS_SLOT2_RUMBLE : guitar ? NDS_SLOT2_GUITAR
	    : optionIs(environ_cb, "arq_nds_slot2", "memory") ? NDS_SLOT2_MEMORY : paddle ? NDS_SLOT2_PADDLE : piano ? NDS_SLOT2_PIANO
	    : NDS_SLOT2_EMPTY);
}

static void gbaPathFor(const char* gamePath) {
	const char* slash = strrchr(gamePath, '/');
	const char* back = strrchr(gamePath, '\\');
	if (back && (!slash || back > slash)) {
		slash = back;
	}
	const char* dot = strrchr(gamePath, '.');
	size_t const length = dot && (!slash || dot > slash) ? (size_t) (dot - gamePath) : strlen(gamePath);
	snprintf(gbaPath, sizeof(gbaPath), "%.*s.gba", (int) length, gamePath);
	snprintf(gbaSavePath, sizeof(gbaSavePath), "%.*s.gba.sav", (int) length, gamePath);
}

// The controller's rumble, on while the Rumble Pak's motor switched during the frame.
static struct retro_rumble_interface rumble;
static uint32_t rumbleSeen;
static bool rumbling;

static void updateRumble(void) {
	uint32_t const now = ndsRumble(nds);
	bool const on = now != rumbleSeen;
	rumbleSeen = now;
	if (on != rumbling && rumble.set_rumble_state) {
		rumble.set_rumble_state(0, RETRO_RUMBLE_STRONG, on ? 0xFFFF : 0);
		rumble.set_rumble_state(0, RETRO_RUMBLE_WEAK, on ? 0xFFFF : 0);
	}
	rumbling = on;
}

// The microphone: the frontend's, when it has one and the option asks for it, and L3 held as a
// breath of noise.
static struct retro_microphone_interface micInterface;
static retro_microphone_t* mic;

static void micOpen(void) {
	bool const want = optionIs(environ_cb, "arq_nds_mic", "host");
	if (want && !mic && micInterface.open_mic) {
		retro_microphone_params_t params = { NDS_MIC_RATE };
		mic = micInterface.open_mic(&params);
		if (mic) {
			micInterface.set_mic_state(mic, true);
		}
	} else if (!want && mic) {
		micInterface.close_mic(mic);
		mic = NULL;
	}
}

// The frontend's camera, for both of a DSi's cameras: its newest frame, given to the machine before
// the next frame runs.
static struct retro_camera_callback camera;
static bool cameraAvailable, cameraRunning, cameraFresh;
static uint32_t* cameraPixels;
static unsigned cameraWidth, cameraHeight;

static void cameraFrame(const uint32_t* buffer, unsigned width, unsigned height, size_t pitch) {
	if (!buffer || !width || !height || width > 4096 || height > 4096) {
		return;
	}
	if (width != cameraWidth || height != cameraHeight) {
		uint32_t* grown = realloc(cameraPixels, (size_t) width * height * sizeof(uint32_t));
		if (!grown) {
			return;
		}
		cameraPixels = grown;
		cameraWidth = width;
		cameraHeight = height;
	}
	for (unsigned y = 0; y < height; ++y) {
		memcpy(cameraPixels + (size_t) y * width, (const uint8_t*) buffer + y * pitch, width * sizeof(uint32_t));
	}
	cameraFresh = true;
}

static void cameraUpdate(void) {
	bool const want = cameraAvailable && nds->dsiMode && optionIs(environ_cb, "arq_nds_camera", "host");
	if (want && !cameraRunning && camera.start) {
		cameraRunning = camera.start();
	} else if (!want && cameraRunning) {
		if (camera.stop) {
			camera.stop();
		}
		cameraRunning = false;
		dsiSetCameraImage(nds, 0, NULL, 0, 0);
		dsiSetCameraImage(nds, 1, NULL, 0, 0);
	}
	if (cameraRunning && cameraFresh) {
		cameraFresh = false;
		dsiSetCameraImage(nds, 0, cameraPixels, (int) cameraWidth, (int) cameraHeight);
		dsiSetCameraImage(nds, 1, cameraPixels, (int) cameraWidth, (int) cameraHeight);
	}
}

static void cameraClose(void) {
	if (cameraRunning && camera.stop) {
		camera.stop();
	}
	cameraRunning = cameraFresh = false;
	free(cameraPixels);
	cameraPixels = NULL;
	cameraWidth = cameraHeight = 0;
}

static void micClose(void) {
	if (mic) {
		micInterface.close_mic(mic);
		mic = NULL;
	}
}

// The samples heard before frame f, at NDS_MIC_RATE a second (f * rate * frame length, in two parts
// that each fit in 64 bits).
static uint64_t micSamplesBefore(uint64_t f) {
	uint64_t const perFrame = (uint64_t) NDS_MIC_RATE * NDS_CYCLES_PER_FRAME, second = 2 * (uint64_t) NDS_BUS_HZ;
	return f / second * perFrame + f % second * perFrame / second;
}

static void feedMicrophone(bool blowing) {
	// 547 or 548 samples a frame, at the console's 59.83 frames a second. How many, and the breath's
	// noise, go by the frame's number, so a frame run again (run-ahead, netplay) hears the same.
	static int16_t samples[1024];
	uint64_t const frame = nds->frame;
	int const count = (int) (micSamplesBefore(frame + 1) - micSamplesBefore(frame));
	int got = mic ? micInterface.read_mic(mic, samples, (size_t) count) : 0;
	for (int i = got < 0 ? 0 : got; i < count; ++i) {
		samples[i] = 0;
	}
	if (blowing) {
		uint32_t micSeed = (uint32_t) frame * 2654435761u + 1;
		for (int i = 0; i < count; ++i) {
			micSeed = micSeed * 1103515245u + 12345u;
			int const v = samples[i] + (int) ((micSeed >> 16) & 0xFFFF) - 0x8000;
			samples[i] = (int16_t) (v < -32768 ? -32768 : v > 32767 ? 32767 : v);
		}
	}
	ndsSetMicrophone(nds, samples, count);
}

// ---- The GPU renderer: Arqulators' gfx on the frontend's Vulkan device or OpenGL context, the 3D drawn
// there (src/gpu) and the picture drawn straight into the frontend's, as arqDC does.

// How many times the console's resolution the picture is (1 with the software renderer)
static int scale = 1;
// Set when the frontend must be told the picture's size again: the scale changed, or Together ended.
static bool geometryAgain;

// A message on the screen for a few seconds.
static void say(const char* text) {
	static char kept[320];
	snprintf(kept, sizeof(kept), "%s", text);
	struct retro_message message = { kept, 300 };
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
}
#ifdef ARQ_NDS_GPU
static struct retro_hw_render_callback hw;
static const struct retro_hw_render_interface_vulkan* vulkan;
static GfxDevice* device;
static struct Gpu* gpu;
// Set when the images must go to a new GPU (readImages).
static bool imagesNewForGpu;
// Compiled programs are kept in the cache folder (cacheFolder), so a game started again doesn't compile them again.
static char cacheDir[4096];

static void gfxSaid(void* user, const char* message) {
	(void) user;
	if (log_cb) {
		log_cb(RETRO_LOG_WARN, "arqNDS: gfx: %s\n", message);
	}
}

static void* glProc(const char* name) {
	return (void*) hw.get_proc_address(name);
}

// The GPU renderer the options ask for: whether (Renderer not Software), its mode, its resolution and
// Texture Upscaling. A change to any of them remakes it at the next frame (gpuApply); only which of
// Vulkan and OpenGL draws waits for the game to start again, as the frontend's context is made then.
struct GpuWanted {
	bool on, fast, smooth;
	int scale, factor;
};

static struct GpuWanted gpuWanted(void) {
	struct GpuWanted w = { 0 };
	w.on = !optionIs(environ_cb, "arq_nds_renderer", "Software");
	w.fast = optionIs(environ_cb, "arq_nds_gpu_mode", "fast");
	const char* resolution = optionValue(environ_cb, "arq_nds_resolution");
	w.scale = resolution ? atoi(resolution) : 2;
	w.scale = w.scale < 1 ? 1 : w.scale > 8 ? 8 : w.scale;
	const char* const up = optionValue(environ_cb, "arq_nds_texture_upscaling");
	w.smooth = up && !strncmp(up, "xbr-", 4);
	const char* const size = up && w.smooth ? up + 4 : up;
	w.factor = size && !strcmp(size, "4x") ? 4 : size && !strcmp(size, "2x") ? 2 : 1;
	return w;
}

// (Field by field: the padding between them isn't kept by copies.)
static bool gpuSame(const struct GpuWanted* a, const struct GpuWanted* b) {
	return a->on == b->on && a->fast == b->fast && a->smooth == b->smooth && a->scale == b->scale && a->factor == b->factor;
}

// What the renderer was last made for (or failed to be made for), so it isn't remade, or tried again,
// every frame.
static struct GpuWanted gpuMadeFor;
static bool gpuTried;

static void gpuUnmake(void) {
	if (nds) {
		gpu3dSetRenderer(nds, NULL);
		video2dKeep3dInfo(nds, false);
	}
	gpuDestroy(gpu);
	gpu = NULL;
}

// The renderer the options ask for on the device, or none for Software. The scale follows.
static void gpuMake(void) {
	struct GpuWanted const w = gpuWanted();
	gpuMadeFor = w;
	gpuTried = true;
	imagesNewForGpu = true;
	scale = 1;
	if (!w.on || !device) {
		return;
	}
	char why[256] = "";
	gpu = gpuCreate(device, w.scale, w.fast, why, sizeof(why));
	if (!gpu) {
		if (log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqNDS: GPU renderer: %s; the software renderer draws\n", why);
		}
		char text[320];
		snprintf(text, sizeof(text), "GPU renderer unavailable (%s): Software draws", why);
		say(text);
		return;
	}
	scale = w.scale;
	if (!gpuSetTextureScale(gpu, w.factor, w.smooth) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqNDS: no room on the GPU for upscaled textures, so they're drawn as they are\n");
	}
	if (log_cb) {
		log_cb(RETRO_LOG_INFO, "arqNDS: GPU renderer on %s, at %dx%s\n", gfxCaps(device)->renderer, scale, w.fast ? ", Fast" : "");
	}
	if (nds) {
		struct Gpu3dRenderer const renderer = gpuRenderer(gpu);
		gpu3dSetRenderer(nds, &renderer);
		video2dKeep3dInfo(nds, true);
	}
}

// The software renderer's picture, for GL (softwareShow).
static GfxTexture* shownSoftware;
static uint32_t* shownPixels;
static int shownSize[2];

static void gpuStop(void) {
	gpuUnmake();
	if (device && shownSoftware) {
		gfxDestroyTexture(device, shownSoftware);
	}
	shownSoftware = NULL;
	free(shownPixels);
	shownPixels = NULL;
	if (device) {
		gfxDestroy(device);
	}
	device = NULL;
}

// The device the frontend's context gave, or why there's none (the software renderer draws then). The
// device stays while the context does, so the options can switch between Software and the GPU renderer
// at any time; with Vulkan it also hands the frontend the software renderer's picture (softwareShow).
static void gpuStart(GfxDevice* made, const char* error) {
	device = made;
	int const old = scale;
	if (!made) {
		if (log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqNDS: GPU renderer: %s; the software renderer draws\n", error);
		}
		gpuMadeFor = gpuWanted();
		gpuTried = true;
		scale = 1;
		if (gpuMadeFor.on) {
			char text[320];
			snprintf(text, sizeof(text), "GPU renderer unavailable (%s): Software draws", error);
			say(text);
		}
	} else {
		gpuMake();
	}
	if (scale != old) {
		geometryAgain = true;
	}
}

// Once a frame: the renderer remade if the options changed. The frontend is told a new size (tellSize) and
// may then make its context again (gpuStart).
static void gpuApply(void) {
	struct GpuWanted const w = gpuWanted();
	if (gpuTried && gpuSame(&w, &gpuMadeFor)) {
		return;
	}
	if (!device && hw.context_type != RETRO_HW_CONTEXT_NONE && !gpuTried) {
		// The frontend hasn't made its context yet (gpuStart comes with it).
		return;
	}
	if (!device) {
		// No context to draw with: the game started without one, or the frontend has none.
		if (w.on && (!gpuTried || !gpuMadeFor.on)) {
			say(hw.context_type == RETRO_HW_CONTEXT_NONE
			        ? "The frontend gave no Vulkan or OpenGL ES 3 context when the game started: Software draws"
			        : "GPU renderer unavailable: Software draws");
		}
		gpuMadeFor = w;
		gpuTried = true;
		return;
	}
	int const old = scale;
	gpuUnmake();
	gpuMake();
	if (scale != old) {
		geometryAgain = true;
	}
}

static void glReset(void) {
	char error[256] = "";
	gpuStop();
	const struct GfxGlOptions glOptions = { .getProcAddress = glProc, .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL };
	gpuStart(gfxGlCreate(&glOptions, error, sizeof(error)), error);
}

static void vulkanReset(void) {
	char error[256] = "the frontend's Vulkan interface is missing or of another version";
	gpuStop();
	vulkan = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*) &vulkan) || !vulkan ||
	    vulkan->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN || vulkan->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) {
		vulkan = NULL;
		gpuStart(NULL, error);
		return;
	}
	const struct GfxVkOptions vkOptions = { .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL };
	gpuStart(gfxVkCreateLibretro(vulkan, &vkOptions, error, sizeof(error)), error);
}

static void contextDestroy(void) {
	gpuStop();
	vulkan = NULL;
}

// The app's cache folder for compiled programs, or system/arqNDS/cache under other frontends.
static void cacheFolder(void) {
	const char* const folder = arqCacheDirectory(environ_cb, "arqNDS");
	snprintf(cacheDir, sizeof(cacheDir), "%s", folder ? folder : "");
}

// A context like the frontend's: GLES 3.0, or a 3.3 core profile (both run gfx's GLSL)
static bool askContext(void) {
	cacheFolder();
	unsigned preferred = RETRO_HW_CONTEXT_NONE;
	environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
	bool const core = preferred == RETRO_HW_CONTEXT_OPENGL_CORE || preferred == RETRO_HW_CONTEXT_OPENGL;
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGL_CORE : RETRO_HW_CONTEXT_OPENGLES3;
	hw.version_major = 3;
	hw.version_minor = core ? 3 : 0;
	hw.context_reset = glReset;
	hw.context_destroy = contextDestroy;
	hw.bottom_left_origin = true;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGLES3 : RETRO_HW_CONTEXT_OPENGL_CORE;
	hw.version_minor = core ? 0 : 3;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	return false;
}

// The frontend's Vulkan device. Where the frontend lets the core have a say in making it, gfx asks for
// what it draws better with.
static bool askVulkan(void) {
	cacheFolder();
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = RETRO_HW_CONTEXT_VULKAN;
	hw.version_major = VK_API_VERSION_1_0;
	hw.context_reset = vulkanReset;
	hw.context_destroy = contextDestroy;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		hw.context_type = RETRO_HW_CONTEXT_NONE;
		return false;
	}
	struct retro_hw_render_context_negotiation_interface support = { RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN, 0 };
	if (environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support) && support.interface_version >= 2) {
		static const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "arqNDS", 1, "arqNDS", 1, VK_API_VERSION_1_1 };
		environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*) gfxVkNegotiation(&app));
	}
	return true;
}

// The frontend's picture for this frame, w by h: with GL its frame buffer, drawn bottom row first as GL
// shows it; with Vulkan the image set_image hands over (pictureGiven)
static GfxTexture* pictureTarget(int w, int h) {
	if (!gpu) {
		return NULL;
	}
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		return gfxVkPicture(device, w, h, GFX_FORMAT_RGBA8);
	}
	return gfxGlScreen(device, (unsigned) hw.get_current_framebuffer(), w, h);
}

static void pictureGiven(GfxTexture* picture) {
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		gfxVkShow(device, picture);
	} else {
		gfxGlPresent(device);
	}
}

// The renderer the options ask for, at its resolution, if the frontend gives it a context
static void askRenderer(void) {
	scale = 1;
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	bool wantVulkan = optionIs(environ_cb, "arq_nds_renderer", "Vulkan"), wantGl = optionIs(environ_cb, "arq_nds_renderer", "OpenGL");
	if (optionIs(environ_cb, "arq_nds_renderer", "Auto")) {
		unsigned preferred = RETRO_HW_CONTEXT_NONE;
		environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
		wantVulkan = preferred == RETRO_HW_CONTEXT_VULKAN;
		wantGl = !wantVulkan;
	}
	// With Software too, the frontend's own kind of context, so the renderer can switch to the GPU later.
	bool const software = !wantVulkan && !wantGl;
	if (software) {
		unsigned preferred = RETRO_HW_CONTEXT_NONE;
		environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
		wantVulkan = preferred == RETRO_HW_CONTEXT_VULKAN;
		wantGl = !wantVulkan;
	}
	struct GpuWanted const w = gpuWanted();
	gpuTried = false;
	if ((wantVulkan && askVulkan()) || (wantGl && askContext()) || (wantVulkan && askContext())) {
		scale = w.on ? w.scale : 1;
	} else if (log_cb) {
		log_cb(RETRO_LOG_WARN, "arqNDS: the frontend gives no %s context; the software renderer draws\n", wantVulkan ? "Vulkan" : "OpenGL");
	}
}
#else
static void askRenderer(void) {
	scale = 1;
}

// A core built without the GPU renderer: Software whatever the options say.
static void gpuApply(void) {
	static bool told;
	if (!told && !optionIs(environ_cb, "arq_nds_renderer", "Software")) {
		told = true;
		say("This build of arqNDS has the Software renderer only");
	}
}
#endif

// ---- The screens: each one's place in the picture the frontend gets (w 0 when it isn't shown).

// The largest layout: a stacked one with a screen at 1.33x (4 pixels to 3) and the widest gap, made 16:9
// (2870 wide). Larger shapes are cut down to it.
enum { GAP_MAX = 90, OUT_MAX_W = 2880, OUT_MAX_H = 2880 };
enum { L_TOP_BOTTOM, L_BOTTOM_TOP, L_LEFT_RIGHT, L_RIGHT_LEFT, L_TOP, L_BOTTOM, L_TOP_INSET, L_BOTTOM_INSET, L_TOP_HYBRID, L_BOTTOM_HYBRID };

// A screen's place: its top left in the picture and how many of the picture's pixels a console pixel
// is (2 for the large screen of an inset layout at 2x).
struct Place {
	int x, y;
	bool shown;
	int zoom;
};

static uint32_t out[OUT_MAX_W * OUT_MAX_H];
static unsigned outW = NDS_WIDTH, outH = 2 * NDS_HEIGHT;
static int layout, gap, shapeW, shapeH;
// Screen Sizes (0 even, 1 the top screen larger, 2 the bottom one), and Large Screen Size's zooms for the
// large and small screens: 3 and 2 for 1.5x, so a console pixel is a whole number of the picture's on both.
static int sizes, largeZoom = 2, smallZoom = 1;
// The inset layouts: the large and small screens' zooms, how much of the small one shows (in 256ths)
// and its corner (bit 0 set on the left, bit 1 at the top).
static int insetLarge = 2, insetSmall = 1, insetAlpha = 256, insetCorner;
static uint32_t insetUnder[768 * 576];
// Screen Rotation: quarter turns clockwise of the whole picture, which is shownW by shownH.
static int rotation;

// The lid, closed by L3 and R3 together (lidCombo while they're held); the screens are black while it's
// closed.
static bool lidClosed, lidCombo, lidComboHeld;
static const uint32_t closedScreen[NDS_WIDTH * NDS_HEIGHT];
static bool swapped, swapHeld;
static struct Place topAt, bottomAt;
// The hybrid layouts' second, small showing of the large screen (the top one, or with copyIsTop false,
// the bottom one); not shown otherwise.
static struct Place copyAt;
static bool copyIsTop;

static void readLayout(void) {
	static const struct OptionChoice layouts[] = {
		{ "top-bottom", L_TOP_BOTTOM }, { "bottom-top", L_BOTTOM_TOP }, { "left-right", L_LEFT_RIGHT },
		{ "right-left", L_RIGHT_LEFT }, { "top", L_TOP }, { "bottom", L_BOTTOM }, { "top-inset", L_TOP_INSET },
		{ "bottom-inset", L_BOTTOM_INSET }, { "top-hybrid", L_TOP_HYBRID }, { "bottom-hybrid", L_BOTTOM_HYBRID },
	};
	layout = optionChoice(environ_cb, "arq_nds_layout", layouts, sizeof(layouts) / sizeof(layouts[0]), L_TOP_BOTTOM);
	static const struct OptionChoice sizeChoices[] = { { "even", 0 }, { "top", 1 }, { "bottom", 2 } };
	sizes = optionChoice(environ_cb, "arq_nds_screen_sizes", sizeChoices, sizeof(sizeChoices) / sizeof(sizeChoices[0]), 0);
	static const struct OptionChoice zooms[] = { { "1.33x", 43 }, { "1.5x", 32 }, { "2x", 21 }, { "3x", 31 } };
	int const large = optionChoice(environ_cb, "arq_nds_large_size", zooms, sizeof(zooms) / sizeof(zooms[0]), 21);
	largeZoom = large / 10;
	smallZoom = large % 10;
	static const struct OptionChoice insetSizes[] = { { "large-size", 0 }, { "half", 21 }, { "third", 31 }, { "quarter", 41 },
		{ "two-thirds", 32 }, { "three-quarters", 43 } };
	int const inset = optionChoice(environ_cb, "arq_nds_inset_size", insetSizes, sizeof(insetSizes) / sizeof(insetSizes[0]), 0);
	insetLarge = inset ? inset / 10 : largeZoom;
	insetSmall = inset ? inset % 10 : smallZoom;
	static const struct OptionChoice opacities[] = { { "100", 256 }, { "75", 192 }, { "50", 128 }, { "25", 64 } };
	insetAlpha = optionChoice(environ_cb, "arq_nds_inset_opacity", opacities, sizeof(opacities) / sizeof(opacities[0]), 256);
	static const struct OptionChoice corners[] = { { "lower-right", 0 }, { "lower-left", 1 }, { "upper-right", 2 }, { "upper-left", 3 } };
	insetCorner = optionChoice(environ_cb, "arq_nds_inset_corner", corners, sizeof(corners) / sizeof(corners[0]), 0);
	const char* g = optionValue(environ_cb, "arq_nds_gap");
	gap = g ? atoi(g) : 0;
	gap = gap < 0 ? 0 : gap > GAP_MAX ? GAP_MAX : gap;
	static const struct OptionChoice shapes[] = { { "4:3", 43 }, { "16:9", 169 }, { "3:2", 32 }, { "1:1", 11 } };
	int const shape = optionChoice(environ_cb, "arq_nds_shape", shapes, sizeof(shapes) / sizeof(shapes[0]), 0);
	shapeW = shape == 43 ? 4 : shape == 169 ? 16 : shape == 32 ? 3 : shape == 11 ? 1 : 0;
	shapeH = shape == 43 ? 3 : shape == 169 ? 9 : shape == 32 ? 2 : shape == 11 ? 1 : 0;
	static const struct OptionChoice turns[] = { { "0", 0 }, { "right", 1 }, { "180", 2 }, { "left", 3 } };
	rotation = optionChoice(environ_cb, "arq_nds_rotation", turns, sizeof(turns) / sizeof(turns[0]), 0);
}

// ---- Background and overlay images: [0] the background, [1] the overlay, as pngRead gives them.

static uint32_t* images[2];
static int imageW[2], imageH[2];
// The layout and options the images were read for, and whether they've changed since compose last
// laid them out (and since the GPU last had them).
static int imagesFor = -1;
static bool imagesNew, imagesNewForGpu;

static void readImages(void) {
	static const char* const layoutNames[] = { "top-bottom", "bottom-top", "left-right", "right-left", "top", "bottom",
		"top-inset", "bottom-inset", "top-hybrid", "bottom-hybrid" };
	static const char* const kinds[2] = { "background", "overlay" };
	bool const wanted[2] = { optionIs(environ_cb, "arq_nds_background", "enabled"), optionIs(environ_cb, "arq_nds_overlay", "enabled") };
	int const key = layout * 4 + wanted[0] + wanted[1] * 2;
	if (key == imagesFor) {
		return;
	}
	imagesFor = key;
	imagesNew = imagesNewForGpu = true;
	const char* system = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system)) {
		system = NULL;
	}
	for (int i = 0; i < 2; ++i) {
		free(images[i]);
		images[i] = NULL;
		if (!wanted[i] || !system) {
			continue;
		}
		char path[4096];
		snprintf(path, sizeof(path), "%s/arqNDS/%s-%s.png", system, kinds[i], layoutNames[layout]);
		images[i] = pngRead(path, &imageW[i], &imageH[i]);
		if (!images[i]) {
			snprintf(path, sizeof(path), "%s/arqNDS/%s.png", system, kinds[i]);
			images[i] = pngRead(path, &imageW[i], &imageH[i]);
		}
		if (!images[i] && log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: no %s image: %s/arqNDS/%s.png or %s-%s.png, 8 bits a channel, not interlaced\n", kinds[i], system, kinds[i],
			       kinds[i], layoutNames[layout]);
		}
	}
}

static unsigned shownW(void) {
	return rotation & 1 ? outH : outW;
}

static unsigned shownH(void) {
	return rotation & 1 ? outW : outH;
}

// A point on the shown picture, each coordinate 0 to 65534, to the same on the layout before it turns.
static void unturn(long* x, long* y) {
	long const u = *x, v = *y;
	switch (rotation) {
	case 1:
		*x = v, *y = 65534 - u;
		break;
	case 2:
		*x = 65534 - u, *y = 65534 - v;
		break;
	case 3:
		*x = 65534 - v, *y = u;
		break;
	}
}

// Where each screen goes, for the layout, the gap and whether L2 has swapped them.
static void arrange(void) {
	struct Place* first = swapped ? &bottomAt : &topAt;
	struct Place* second = swapped ? &topAt : &bottomAt;
	*first = (struct Place) { 0, 0, true, 1 };
	*second = (struct Place) { 0, 0, true, 1 };
	copyAt = (struct Place) { 0, 0, false, 1 };
	int const Z = largeZoom, z = smallZoom;
	switch (layout) {
	case L_TOP_HYBRID:
	case L_BOTTOM_HYBRID: {
		// One screen large, and a column beside it with both small, each in the middle of its half. The
		// column is the taller one below 2x.
		struct Place* large = layout == L_TOP_HYBRID ? first : second;
		struct Place* small = layout == L_TOP_HYBRID ? second : first;
		bool const largeIsTop = large == &topAt;
		int const height = NDS_HEIGHT * (Z > 2 * z ? Z : 2 * z);
		int const half = height / 2, inHalf = (half - NDS_HEIGHT * z) / 2;
		*large = (struct Place) { 0, (height - NDS_HEIGHT * Z) / 2, true, Z };
		*small = (struct Place) { Z * NDS_WIDTH, (largeIsTop ? half : 0) + inHalf, true, z };
		copyAt = (struct Place) { Z * NDS_WIDTH, (largeIsTop ? 0 : half) + inHalf, true, z };
		copyIsTop = largeIsTop;
		outW = (unsigned) (Z + z) * NDS_WIDTH;
		outH = (unsigned) height;
		break;
	}
	case L_TOP_INSET:
	case L_BOTTOM_INSET: {
		// One screen large, the other smaller in one of its corners (Inset Screen Size and Corner).
		struct Place* large = layout == L_TOP_INSET ? first : second;
		struct Place* small = layout == L_TOP_INSET ? second : first;
		int const L = insetLarge, S = insetSmall;
		large->zoom = L;
		small->zoom = S;
		small->x = insetCorner & 1 ? 0 : (L - S) * NDS_WIDTH;
		small->y = insetCorner & 2 ? 0 : (L - S) * NDS_HEIGHT;
		outW = (unsigned) L * NDS_WIDTH;
		outH = (unsigned) L * NDS_HEIGHT;
		break;
	}
	case L_TOP:
		second->shown = false;
		outW = NDS_WIDTH;
		outH = NDS_HEIGHT;
		break;
	case L_BOTTOM:
		first->shown = false;
		outW = NDS_WIDTH;
		outH = NDS_HEIGHT;
		break;
	default: {
		// One screen over the other, or side by side: Screen Sizes makes one of them (the first shown, or
		// the second; L2 swaps them) the large one, the other in the middle of the space beside it.
		if (sizes) {
			first->zoom = sizes == 1 ? Z : z;
			second->zoom = sizes == 1 ? z : Z;
		}
		// before is the screen above or on the left.
		bool const sideBySide = layout == L_LEFT_RIGHT || layout == L_RIGHT_LEFT;
		struct Place* before = layout == L_BOTTOM_TOP || layout == L_RIGHT_LEFT ? second : first;
		struct Place* after = before == first ? second : first;
		// The gap is in the console's pixels, as the small screen shows them.
		int const between = gap * (sizes ? z : 1);
		int const w1 = NDS_WIDTH * before->zoom, h1 = NDS_HEIGHT * before->zoom;
		int const w2 = NDS_WIDTH * after->zoom, h2 = NDS_HEIGHT * after->zoom;
		if (sideBySide) {
			int const h = h1 > h2 ? h1 : h2;
			before->y = (h - h1) / 2;
			after->x = w1 + between;
			after->y = (h - h2) / 2;
			outW = (unsigned) (w1 + between + w2);
			outH = (unsigned) h;
		} else {
			int const w = w1 > w2 ? w1 : w2;
			before->x = (w - w1) / 2;
			after->x = (w - w2) / 2;
			after->y = h1 + between;
			outW = (unsigned) w;
			outH = (unsigned) (h1 + between + h2);
		}
		break;
	}
	}
	// The Picture Shape: black space on two sides, the screens in the middle.
	// The shape is the turned picture's, so the layout's is the other way round when it turns a quarter.
	if (shapeW) {
		unsigned const sw = (unsigned) (rotation & 1 ? shapeH : shapeW), sh = (unsigned) (rotation & 1 ? shapeW : shapeH);
		unsigned w = outW, h = outH;
		if (outW * sh < outH * sw) {
			w = (outH * sw + sh - 1) / sh;
		} else {
			h = (outW * sh + sw - 1) / sw;
		}
		w = w > OUT_MAX_W ? OUT_MAX_W : w;
		h = h > OUT_MAX_H ? OUT_MAX_H : h;
		int const dx = (int) (w - outW) / 2, dy = (int) (h - outH) / 2;
		topAt.x += dx;
		topAt.y += dy;
		bottomAt.x += dx;
		bottomAt.y += dy;
		copyAt.x += dx;
		copyAt.y += dy;
		outW = w;
		outH = h;
	}
}

// How many of the shown picture's pixels one of the layout's is: the renderer's resolution, or less when
// the layout's small screen is already enlarged (1.5x, an inset of two thirds), as more would only repeat
// what was drawn, at a small GPU's cost. A console pixel never gets fewer than the renderer drew.
static int pictureScale(void) {
	int const least = !topAt.shown ? bottomAt.zoom : !bottomAt.shown ? topAt.zoom : topAt.zoom < bottomAt.zoom ? topAt.zoom : bottomAt.zoom;
	return (scale + least - 1) / least;
}

// Whether the inset layouts' small screen is see-through (Inset Screen Opacity), with both shown.
static bool seeThroughInset(void) {
	return insetAlpha < 256 && (layout == L_TOP_INSET || layout == L_BOTTOM_INSET) && topAt.shown && bottomAt.shown;
}

// Whether the picture's pixel (x, y) shows a place's screen, and where on it: the inset screen covers
// the large one's corner.
static bool onScreen(const struct Place* at, const struct Place* other, int x, int y, int* sx, int* sy) {
	if (!at->shown || x < at->x || y < at->y || x >= at->x + NDS_WIDTH * at->zoom || y >= at->y + NDS_HEIGHT * at->zoom) {
		return false;
	}
	if (other->shown && other->zoom < at->zoom && x >= other->x && y >= other->y && x < other->x + NDS_WIDTH * other->zoom &&
	    y < other->y + NDS_HEIGHT * other->zoom) {
		return false;
	}
	*sx = (x - at->x) / at->zoom;
	*sy = (y - at->y) / at->zoom;
	return true;
}

// The picture's size as the frontend was last told, and the longest side it was told a picture can have.
// That's what pictures have needed so far, not the most any option could ask for: a frontend makes frame
// buffers that size (RetroArch a square of the next power of two, three of them with threaded video), and
// the most there could be at 3x took a gigabyte each. The least covers most layouts at 1x.
enum { SIDE_LEAST = 1024 };
static unsigned toldW, toldH, toldSide;

static void avInfo(struct retro_system_av_info* info, unsigned w, unsigned h) {
	memset(info, 0, sizeof(*info));
	unsigned const side = w > h ? w : h;
	toldSide = side > toldSide ? side : toldSide;
	toldSide = toldSide < SIDE_LEAST ? SIDE_LEAST : toldSide;
	toldW = w;
	toldH = h;
	info->geometry = (struct retro_game_geometry) { w, h, toldSide, toldSide, (float) w / (float) h };
	// 263 lines of 355 dots, 6 cycles of the 33.5 MHz bus each: about 59.83 frames a second.
	info->timing.fps = (double) NDS_BUS_HZ * 2 / NDS_CYCLES_PER_FRAME;
	info->timing.sample_rate = 32768;
}

// Tells the frontend the picture's new size. One longer than it was told of makes it make its frame
// buffers again, and maybe its context with them (gpuStart). Only from retro_run.
static void tellSize(unsigned w, unsigned h) {
	bool const larger = w > toldSide || h > toldSide;
	struct retro_system_av_info info;
	avInfo(&info, w, h);
	if (!larger || !environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info)) {
		environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &info.geometry);
	}
}

// ---- Players: with Shared Controls Everyone, every player's buttons, sticks and touches play the one
// console, as netplay's players share it; Off plays player 1's alone.

enum { PLAYERS_MOST = 4 };
static unsigned players = 1;

// ---- Touch buttons: up to four RetroPad buttons that each touch a place on the bottom screen the
// options choose. A button given to one does only that: its own job (a DS button, the screen swap, the
// microphone) is left out while it is.

enum { TOUCH_BUTTONS = 4 };
static const struct TouchButtonId {
	const char* value;
	const char* label;
	unsigned id;
} touchButtonIds[] = {
	{ "a", "A", RETRO_DEVICE_ID_JOYPAD_A }, { "b", "B", RETRO_DEVICE_ID_JOYPAD_B }, { "x", "X", RETRO_DEVICE_ID_JOYPAD_X },
	{ "y", "Y", RETRO_DEVICE_ID_JOYPAD_Y }, { "l", "L", RETRO_DEVICE_ID_JOYPAD_L }, { "r", "R", RETRO_DEVICE_ID_JOYPAD_R },
	{ "l2", "L2", RETRO_DEVICE_ID_JOYPAD_L2 }, { "r2", "R2", RETRO_DEVICE_ID_JOYPAD_R2 },
	{ "l3", "L3", RETRO_DEVICE_ID_JOYPAD_L3 }, { "r3", "R3", RETRO_DEVICE_ID_JOYPAD_R3 },
	{ "select", "Select", RETRO_DEVICE_ID_JOYPAD_SELECT }, { "start", "Start", RETRO_DEVICE_ID_JOYPAD_START },
};
enum { TOUCH_STEP = 4 };
static struct {
	bool on;
	unsigned id;
	int x, y;
} touchButtons[TOUCH_BUTTONS];
// The RetroPad buttons given to touch buttons, a bit for each.
static unsigned touchTaken;

// Fills in the touch buttons' choices: Off and the buttons, and every TOUCH_STEP pixels across and down.
static void touchButtonChoices(void) {
	static char across[NDS_WIDTH / TOUCH_STEP][4], down[NDS_HEIGHT / TOUCH_STEP][4];
	for (int i = 0; i < NDS_WIDTH / TOUCH_STEP; ++i) {
		snprintf(across[i], sizeof(across[i]), "%d", i * TOUCH_STEP);
	}
	for (int i = 0; i < NDS_HEIGHT / TOUCH_STEP; ++i) {
		snprintf(down[i], sizeof(down[i]), "%d", i * TOUCH_STEP);
	}
	for (struct retro_core_option_v2_definition* d = optionDefinitions; d->key; ++d) {
		if (!strcmp(d->key, "arq_nds_cursor_button")) {
			// The buttons it doesn't take over while held.
			int n = 0;
			d->values[n].value = "off";
			d->values[n++].label = "Off";
			for (size_t i = 0; i < sizeof(touchButtonIds) / sizeof(touchButtonIds[0]); ++i) {
				if (touchButtonIds[i].id != RETRO_DEVICE_ID_JOYPAD_A && touchButtonIds[i].id != RETRO_DEVICE_ID_JOYPAD_START) {
					d->values[n].value = touchButtonIds[i].value;
					d->values[n++].label = touchButtonIds[i].label;
				}
			}
			d->values[n].value = NULL;
			d->values[n].label = NULL;
			continue;
		}
		if (strncmp(d->key, "arq_nds_touch_button_", 21)) {
			continue;
		}
		size_t const length = strlen(d->key);
		int n = 0;
		if (d->key[length - 2] == '_') {
			char const axis = d->key[length - 1];
			int const count = axis == 'x' ? NDS_WIDTH / TOUCH_STEP : NDS_HEIGHT / TOUCH_STEP;
			for (int i = 0; i < count; ++i) {
				d->values[n].value = axis == 'x' ? across[i] : down[i];
				d->values[n++].label = NULL;
			}
		} else {
			d->values[n].value = "off";
			d->values[n++].label = "Off";
			for (size_t i = 0; i < sizeof(touchButtonIds) / sizeof(touchButtonIds[0]); ++i) {
				d->values[n].value = touchButtonIds[i].value;
				d->values[n++].label = touchButtonIds[i].label;
			}
		}
		d->values[n].value = NULL;
		d->values[n].label = NULL;
	}
}

// The Cursor Button (arq_nds_cursor_button): the RetroPad button, or -1, and whether it's held this
// frame, which takes the D-pad, A and Start from the game.
static int cursorButton = -1;
static bool cursorMode;
static bool heldRaw(unsigned id);

// Once a frame: which buttons touch where, and the Cursor Button.
static void readTouchButtons(void) {
	touchTaken = 0;
	const char* const cb = optionValue(environ_cb, "arq_nds_cursor_button");
	cursorButton = -1;
	for (size_t i = 0; cb && i < sizeof(touchButtonIds) / sizeof(touchButtonIds[0]); ++i) {
		if (!strcmp(cb, touchButtonIds[i].value) && touchButtonIds[i].id != RETRO_DEVICE_ID_JOYPAD_A &&
		    touchButtonIds[i].id != RETRO_DEVICE_ID_JOYPAD_START) {
			cursorButton = (int) touchButtonIds[i].id;
		}
	}
	for (int b = 0; b < TOUCH_BUTTONS; ++b) {
		char key[40];
		snprintf(key, sizeof(key), "arq_nds_touch_button_%d", b + 1);
		const char* const button = optionValue(environ_cb, key);
		touchButtons[b].on = false;
		for (size_t i = 0; button && i < sizeof(touchButtonIds) / sizeof(touchButtonIds[0]); ++i) {
			if (!strcmp(button, touchButtonIds[i].value)) {
				touchButtons[b].on = true;
				touchButtons[b].id = touchButtonIds[i].id;
				touchTaken |= 1u << touchButtonIds[i].id;
			}
		}
		snprintf(key, sizeof(key), "arq_nds_touch_button_%d_x", b + 1);
		const char* const x = optionValue(environ_cb, key);
		snprintf(key, sizeof(key), "arq_nds_touch_button_%d_y", b + 1);
		const char* const y = optionValue(environ_cb, key);
		int const tx = x ? atoi(x) : NDS_WIDTH / 2, ty = y ? atoi(y) : NDS_HEIGHT / 2;
		touchButtons[b].x = tx < 0 ? 0 : tx > NDS_WIDTH - 1 ? NDS_WIDTH - 1 : tx;
		touchButtons[b].y = ty < 0 ? 0 : ty > NDS_HEIGHT - 1 ? NDS_HEIGHT - 1 : ty;
	}
	if (cursorButton >= 0) {
		// A button that's both a touch button and the Cursor Button only touches.
		cursorButton = touchTaken & (1u << cursorButton) ? -1 : cursorButton;
	}
	cursorMode = cursorButton >= 0 && heldRaw((unsigned) cursorButton);
}

// Whether any player holds the button, whatever job it has.
static bool heldRaw(unsigned id) {
	for (unsigned port = 0; port < players; ++port) {
		if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, id)) {
			return true;
		}
	}
	return false;
}

static bool held(unsigned id) {
	if (touchTaken & (1u << id) || (cursorButton >= 0 && id == (unsigned) cursorButton)) {
		return false;
	}
	if (cursorMode && (id == RETRO_DEVICE_ID_JOYPAD_UP || id == RETRO_DEVICE_ID_JOYPAD_DOWN || id == RETRO_DEVICE_ID_JOYPAD_LEFT ||
	                   id == RETRO_DEVICE_ID_JOYPAD_RIGHT || id == RETRO_DEVICE_ID_JOYPAD_A || id == RETRO_DEVICE_ID_JOYPAD_START)) {
		return false;
	}
	for (unsigned port = 0; port < players; ++port) {
		if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, id)) {
			return true;
		}
	}
	return false;
}

// ---- Touching: a mouse or touchscreen through the frontend's pointer, or the stick's cursor. The
// cursor goes on from frame to frame, so states hold it too (retro_serialize).

static int cursorX = NDS_WIDTH / 2 << 8, cursorY = NDS_HEIGHT / 2 << 8;
static int cursorShown;
// Frames the Cursor Button's D-pad has moved the cursor in a row, for its speed.
static int cursorRun;

// The stick's x or y as a cursor step in 1/256 pixels: up to 4 pixels a frame, nothing in the middle.
static int stickStep(int value) {
	enum { DEAD = 6000, MOST = 4 << 8 };
	int const size = value < 0 ? -value : value;
	if (size <= DEAD) {
		return 0;
	}
	int const step = (int) ((long) (size - DEAD) * MOST / (32767 - DEAD));
	return value < 0 ? -step : step;
}

static void touch(bool* touching, int* x, int* y) {
	*touching = false;
	// The first player whose pointer is on the bottom screen.
	for (unsigned port = 0; port < players; ++port) {
		if (!input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) || !bottomAt.shown) {
			continue;
		}
		int const px = input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
		int const py = input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
		long qx = (long) px + 0x7FFF, qy = (long) py + 0x7FFF;
		unturn(&qx, &qy);
		int const ox = (int) (qx * (long) outW / 0xFFFF);
		int const oy = (int) (qy * (long) outH / 0xFFFF);
		int tx, ty;
		if (onScreen(&bottomAt, &topAt, ox, oy, &tx, &ty) || (!copyIsTop && onScreen(&copyAt, &topAt, ox, oy, &tx, &ty))) {
			*touching = true;
			*x = tx;
			*y = ty;
			cursorShown = 0;
			return;
		}
	}
	// Then the first touch button held.
	for (int b = 0; b < TOUCH_BUTTONS; ++b) {
		if (touchButtons[b].on && heldRaw(touchButtons[b].id)) {
			*touching = true;
			*x = touchButtons[b].x;
			*y = touchButtons[b].y;
			return;
		}
	}
	bool const stick = !optionIs(environ_cb, "arq_nds_cursor", "disabled");
	if (!stick && !cursorMode) {
		cursorShown = 0;
		cursorRun = 0;
		return;
	}
	// One cursor, which every player's right stick moves, and the D-pad while the Cursor Button is held:
	// half a pixel a frame at first, up to 4 after about three quarters of a second.
	int dx = 0, dy = 0;
	if (cursorMode) {
		int const sx = (heldRaw(RETRO_DEVICE_ID_JOYPAD_RIGHT) ? 1 : 0) - (heldRaw(RETRO_DEVICE_ID_JOYPAD_LEFT) ? 1 : 0);
		int const sy = (heldRaw(RETRO_DEVICE_ID_JOYPAD_DOWN) ? 1 : 0) - (heldRaw(RETRO_DEVICE_ID_JOYPAD_UP) ? 1 : 0);
		cursorRun = sx || sy ? cursorRun + 1 : 0;
		int const step = 128 + (cursorRun > 42 ? 42 : cursorRun) * 21;
		dx = sx * step;
		dy = sy * step;
	} else {
		cursorRun = 0;
	}
	for (unsigned port = 0; port < players && stick; ++port) {
		dx += stickStep(input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X));
		dy += stickStep(input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y));
	}
	bool const pressed = (stick && ((!guitar && held(RETRO_DEVICE_ID_JOYPAD_R2)) || (held(RETRO_DEVICE_ID_JOYPAD_R3) && !lidCombo))) ||
	                     (cursorMode && heldRaw(RETRO_DEVICE_ID_JOYPAD_A));
	if (dx || dy || pressed) {
		// Shown for three seconds after it last moved or touched.
		cursorShown = 180;
	} else if (cursorShown) {
		cursorShown--;
	}
	// The stick moves the cursor as the picture shows it, turned or not.
	int const turnedX[4] = { dx, dy, -dx, -dy }, turnedY[4] = { dy, -dx, -dy, dx };
	cursorX += turnedX[rotation];
	cursorY += turnedY[rotation];
	cursorX = cursorX < 0 ? 0 : cursorX > (NDS_WIDTH - 1) << 8 ? (NDS_WIDTH - 1) << 8 : cursorX;
	cursorY = cursorY < 0 ? 0 : cursorY > (NDS_HEIGHT - 1) << 8 ? (NDS_HEIGHT - 1) << 8 : cursorY;
	if (pressed) {
		*touching = true;
		*x = cursorX >> 8;
		*y = cursorY >> 8;
	}
}

// The cursor over the bottom screen in the picture: a small cross, white with a dark edge, on each
// showing of it.
static void drawCursorOn(const struct Place* at);

static void drawCursor(void) {
	if (!cursorShown) {
		return;
	}
	drawCursorOn(&bottomAt);
	if (!copyIsTop) {
		drawCursorOn(&copyAt);
	}
}

static void drawCursorOn(const struct Place* at) {
	if (!at->shown) {
		return;
	}
	int const z = at->zoom;
	int const cx = at->x + (cursorX >> 8) * z, cy = at->y + (cursorY >> 8) * z;
	for (int pass = 0; pass < 2; ++pass) {
		uint32_t const colour = pass ? 0xFFFFFF : 0x202020;
		int const width = pass ? 0 : 1;
		for (int d = -5; d <= 5; ++d) {
			for (int w = -width; w <= width; ++w) {
				int const points[2][2] = { { cx + d, cy + w }, { cx + w, cy + d } };
				for (int p = 0; p < 2; ++p) {
					int const x = points[p][0], y = points[p][1];
					int sx, sy;
					if (onScreen(at, &topAt, x, y, &sx, &sy)) {
						out[y * outW + x] = colour;
					}
				}
			}
		}
	}
}

static void compose(void);

// The picture to the frontend: on the GPU at the renderer's resolution, or the layout as it is.
// ---- Together: a second console beside the first, linked to it (Local Wireless: Together). It is
// another copy of this core: the library copied and loaded again, so it has all of its own state,
// running its frames on a thread of its own while this one runs. It draws with Software, saves in
// "arqNDS Together" in the save folder, starts the same game or (Together Console: Console Menu) the
// console's menu, for DS Download Play, and takes the controls when Together Controls says so. Its
// picture goes beside this console's (Software renderer, unturned).

#if !defined(_WIN32)
static struct {
	void* lib;
	char libPath[1024];
	void (*setEnvironment)(retro_environment_t);
	void (*setVideo)(retro_video_refresh_t);
	void (*setAudio)(retro_audio_sample_t);
	void (*setAudioBatch)(retro_audio_sample_batch_t);
	void (*setPoll)(retro_input_poll_t);
	void (*setInput)(retro_input_state_t);
	void (*init)(void);
	void (*deinit)(void);
	bool (*load)(const struct retro_game_info*);
	void (*unload)(void);
	void (*run)(void);
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t wake;
	bool go, done, quit, running, menu, updated;
	uint32_t* frame;
	unsigned w, h;
	char saveDir[1024];
} pair = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
static char gamePath[4096];
static bool pairControls;
static retro_input_state_t realInput;

static bool pairEnvironment(unsigned cmd, void* data) {
	switch (cmd) {
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
	case RETRO_ENVIRONMENT_SET_MESSAGE:
		return environ_cb(cmd, data);
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*(const char**) data = pair.saveDir;
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		struct retro_variable* const v = data;
		// On the channel in its save folder, which this console joins too; no GPU, online, script or
		// debugger of its own.
		static const char* const fixed[][2] = { { "arq_nds_local_wireless", "on" }, { "arq_nds_renderer", "Software" },
			{ "arq_nds_online", "off" }, { "arq_nds_lua", "off" }, { "arq_nds_debugger", "off" },
			{ "arq_nds_shared_controls", "off" } };
		for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
			if (!strcmp(v->key, fixed[i][0])) {
				v->value = fixed[i][1];
				return true;
			}
		}
		if (!strcmp(v->key, "arq_nds_start") && pair.menu) {
			v->value = "menu";
			return true;
		}
		return environ_cb(cmd, data);
	}
	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
		*(bool*) data = pair.updated;
		pair.updated = false;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return *(const enum retro_pixel_format*) data == RETRO_PIXEL_FORMAT_XRGB8888;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		*(bool*) data = false;
		return true;
	case RETRO_ENVIRONMENT_SET_GEOMETRY:
	case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
	case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
	case RETRO_ENVIRONMENT_SET_VARIABLES:
	case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
	case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
		return true;
	}
	return false;
}

static void pairVideo(const void* data, unsigned w, unsigned h, size_t pitch) {
	if (!data || data == RETRO_HW_FRAME_BUFFER_VALID || w == 0 || h == 0) {
		return;
	}
	pthread_mutex_lock(&pair.lock);
	if (w != pair.w || h != pair.h) {
		free(pair.frame);
		pair.frame = malloc((size_t) w * h * sizeof(uint32_t));
		pair.w = pair.frame ? w : 0;
		pair.h = pair.frame ? h : 0;
	}
	for (unsigned y = 0; pair.frame && y < h; ++y) {
		memcpy(pair.frame + (size_t) y * w, (const uint8_t*) data + (size_t) y * pitch, w * sizeof(uint32_t));
	}
	pthread_mutex_unlock(&pair.lock);
}

static void pairAudio(int16_t left, int16_t right) {
	(void) left;
	(void) right;
}

static size_t pairAudioBatch(const int16_t* data, size_t frames) {
	(void) data;
	return frames;
}

static void pairPoll(void) {
}

// The controls go to one console: the second while Together Controls says so.
static int16_t pairInput(unsigned port, unsigned device, unsigned index, unsigned id) {
	return pairControls && realInput ? realInput(port, device, index, id) : 0;
}

static int16_t mainInput(unsigned port, unsigned device, unsigned index, unsigned id) {
	return pair.running && pairControls ? 0 : realInput ? realInput(port, device, index, id) : 0;
}

static void* pairThread(void* unused) {
	(void) unused;
	pthread_mutex_lock(&pair.lock);
	for (;;) {
		while (!pair.go && !pair.quit) {
			pthread_cond_wait(&pair.wake, &pair.lock);
		}
		if (pair.quit) {
			break;
		}
		pair.go = false;
		pthread_mutex_unlock(&pair.lock);
		pair.run();
		pthread_mutex_lock(&pair.lock);
		pair.done = true;
		pthread_cond_broadcast(&pair.wake);
	}
	pthread_mutex_unlock(&pair.lock);
	return NULL;
}

static void pairStop(void) {
	if (pair.running) {
		pthread_mutex_lock(&pair.lock);
		pair.quit = true;
		pthread_cond_broadcast(&pair.wake);
		pthread_mutex_unlock(&pair.lock);
		pthread_join(pair.thread, NULL);
		pair.unload();
		pair.deinit();
		pair.running = false;
	}
	if (pair.lib) {
		dlclose(pair.lib);
		pair.lib = NULL;
		unlink(pair.libPath);
	}
	free(pair.frame);
	pair.frame = NULL;
	pair.w = pair.h = 0;
}

static bool copyFile(const char* from, const char* to) {
	FILE* const in = fopen(from, "rb");
	FILE* const out = in ? fopen(to, "wb") : NULL;
	bool ok = in && out;
	char buffer[65536];
	size_t n;
	while (ok && (n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
		ok = fwrite(buffer, 1, n, out) == n;
	}
	if (in) {
		fclose(in);
	}
	if (out && fclose(out) != 0) {
		ok = false;
	}
	return ok;
}

static bool pairStart(const char* saveFolder, char* error, size_t errorSize) {
	Dl_info self;
	if (!gamePath[0] || !dladdr((void*) retro_run, &self) || !self.dli_fname) {
		snprintf(error, errorSize, "can't find this core's library");
		return false;
	}
	// A copy of the library, somewhere it can be loaded from.
	const char* const places[] = { getenv("TMPDIR"), "/tmp", saveFolder };
	for (size_t i = 0; i < sizeof(places) / sizeof(places[0]) && !pair.lib; ++i) {
		if (!places[i] || !*places[i]) {
			continue;
		}
		snprintf(pair.libPath, sizeof(pair.libPath), "%s/arqnds-together-%ld.so", places[i], (long) getpid());
		if (copyFile(self.dli_fname, pair.libPath)) {
			pair.lib = dlopen(pair.libPath, RTLD_NOW | RTLD_LOCAL);
			if (!pair.lib) {
				unlink(pair.libPath);
			}
		}
	}
	if (!pair.lib) {
		snprintf(error, errorSize, "can't load a second copy of the core");
		return false;
	}
#define PAIR_FUNCTION(field, name) *(void**) &pair.field = dlsym(pair.lib, name)
	PAIR_FUNCTION(setEnvironment, "retro_set_environment");
	PAIR_FUNCTION(setVideo, "retro_set_video_refresh");
	PAIR_FUNCTION(setAudio, "retro_set_audio_sample");
	PAIR_FUNCTION(setAudioBatch, "retro_set_audio_sample_batch");
	PAIR_FUNCTION(setPoll, "retro_set_input_poll");
	PAIR_FUNCTION(setInput, "retro_set_input_state");
	PAIR_FUNCTION(init, "retro_init");
	PAIR_FUNCTION(deinit, "retro_deinit");
	PAIR_FUNCTION(load, "retro_load_game");
	PAIR_FUNCTION(unload, "retro_unload_game");
	PAIR_FUNCTION(run, "retro_run");
#undef PAIR_FUNCTION
	if (!pair.setEnvironment || !pair.setVideo || !pair.setAudio || !pair.setAudioBatch || !pair.setPoll || !pair.setInput
	    || !pair.init || !pair.deinit || !pair.load || !pair.unload || !pair.run) {
		pairStop();
		snprintf(error, errorSize, "the core's copy lacks a libretro function");
		return false;
	}
	pair.setEnvironment(pairEnvironment);
	pair.setVideo(pairVideo);
	pair.setAudio(pairAudio);
	pair.setAudioBatch(pairAudioBatch);
	pair.setPoll(pairPoll);
	pair.setInput(pairInput);
	pair.init();
	pair.menu = optionIs(environ_cb, "arq_nds_together_console", "menu");
	struct retro_game_info const game = { gamePath, NULL, 0, NULL };
	if (!pair.load(&game)) {
		pair.deinit();
		pairStop();
		snprintf(error, errorSize, "the second console couldn't start the game");
		return false;
	}
	pair.go = pair.done = pair.quit = false;
	if (pthread_create(&pair.thread, NULL, pairThread, NULL) != 0) {
		pair.unload();
		pair.deinit();
		pairStop();
		snprintf(error, errorSize, "can't start the second console's thread");
		return false;
	}
	pair.running = true;
	return true;
}

// Each frame the second console runs at the same time as this one: started before, waited for after.
static void pairFrameStart(void) {
	if (!pair.running) {
		return;
	}
	pthread_mutex_lock(&pair.lock);
	pair.go = true;
	pair.done = false;
	pthread_cond_broadcast(&pair.wake);
	pthread_mutex_unlock(&pair.lock);
}

static void pairFrameEnd(void) {
	if (!pair.running) {
		return;
	}
	pthread_mutex_lock(&pair.lock);
	while (!pair.done) {
		pthread_cond_wait(&pair.wake, &pair.lock);
	}
	pthread_mutex_unlock(&pair.lock);
}

// This console's picture with the second's to its right, as one.
static bool softwareShow(const uint32_t* pixels, unsigned w, unsigned h);
static bool pairPresent(const uint32_t* pixels, unsigned w, unsigned h) {
	if (!pair.running) {
		return false;
	}
	static uint32_t* both;
	static size_t room;
	pthread_mutex_lock(&pair.lock);
	unsigned const W = w + pair.w, H = h > pair.h ? h : pair.h;
	if ((size_t) W * H > room) {
		free(both);
		room = (size_t) W * H;
		both = malloc(room * sizeof(uint32_t));
	}
	if (!both) {
		room = 0;
		pthread_mutex_unlock(&pair.lock);
		return false;
	}
	for (unsigned y = 0; y < H; ++y) {
		uint32_t* const row = both + (size_t) y * W;
		if (y < h) {
			memcpy(row, pixels + (size_t) y * w, w * sizeof(uint32_t));
		} else {
			memset(row, 0, w * sizeof(uint32_t));
		}
		if (y < pair.h) {
			memcpy(row + w, pair.frame + (size_t) y * pair.w, pair.w * sizeof(uint32_t));
		} else {
			memset(row + w, 0, pair.w * sizeof(uint32_t));
		}
	}
	pthread_mutex_unlock(&pair.lock);
	if (W != toldW || H != toldH) {
		tellSize(W, H);
	}
	if (!softwareShow(both, W, H)) {
		video_cb(both, W, H, W * sizeof(uint32_t));
	}
	return true;
}
#else
static char gamePath[4096];
static bool pairControls;
static retro_input_state_t realInput;
static int16_t mainInput(unsigned port, unsigned device, unsigned index, unsigned id) {
	return realInput ? realInput(port, device, index, id) : 0;
}
static void pairStop(void) {
}
static bool pairStart(const char* saveFolder, char* error, size_t errorSize) {
	(void) saveFolder;
	snprintf(error, errorSize, "Together isn't in Windows builds yet");
	return false;
}
static void pairFrameStart(void) {
}
static void pairFrameEnd(void) {
}
static bool pairPresent(const uint32_t* pixels, unsigned w, unsigned h) {
	(void) pixels;
	(void) w;
	(void) h;
	return false;
}
#endif

// The software renderer's picture where the frontend's Vulkan device is there but the GPU renderer
// couldn't start on it: the frontend shows only the images set_image hands it, so the picture goes into
// one of them.
static bool softwareShow(const uint32_t* pixels, unsigned w, unsigned h) {
#ifdef ARQ_NDS_GPU
	if (gpu || !device) {
		return false;
	}
	if (hw.context_type != RETRO_HW_CONTEXT_VULKAN) {
		// With GL, the picture goes into the frontend's frame buffer as the GPU renderer's does: a frontend
		// given software frames under a GL context it made for the core may not show them.
		int const size[2] = { (int) w, (int) h };
		if (shownSoftware && (shownSize[0] != size[0] || shownSize[1] != size[1])) {
			gfxDestroyTexture(device, shownSoftware);
			shownSoftware = NULL;
		}
		if (!shownSoftware) {
			struct GfxTextureInfo const info = { size[0], size[1], GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED | GFX_TEXTURE_TARGET, 1 };
			uint32_t* const room = realloc(shownPixels, (size_t) w * h * sizeof(uint32_t));
			if (!room) {
				return false;
			}
			shownPixels = room;
			if (!(shownSoftware = gfxCreateTexture(device, &info))) {
				return false;
			}
			shownSize[0] = size[0], shownSize[1] = size[1];
		}
		GfxTexture* const screen = gfxGlScreen(device, (unsigned) hw.get_current_framebuffer(), size[0], size[1]);
		if (!screen) {
			return false;
		}
		// Red and blue swapped here, all at once: gfx swaps a BGRA8 target's a row at a time with an upload
		// each, which took over 7 ms a frame on a small GPU's driver.
		for (size_t i = 0; i < (size_t) w * h; ++i) {
			uint32_t const c = pixels[i];
			shownPixels[i] = 0xFF000000u | (c & 0xFF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16;
		}
		gfxUploadTexture(device, shownSoftware, 0, 0, size[0], size[1], shownPixels, w * sizeof(uint32_t));
		int const rect[4] = { 0, 0, size[0], size[1] };
		gfxBlitTexture(device, screen, rect, shownSoftware, rect, GFX_NEAREST);
		gfxGlPresent(device);
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, w, h, 0);
		return true;
	}
	GfxTexture* const picture = gfxVkPicture(device, (int) w, (int) h, GFX_FORMAT_BGRA8);
	if (!picture) {
		return false;
	}
	gfxUploadTexture(device, picture, 0, 0, (int) w, (int) h, pixels, w * sizeof(uint32_t));
	gfxVkShow(device, picture);
	video_cb(RETRO_HW_FRAME_BUFFER_VALID, w, h, 0);
	return true;
#else
	(void) pixels;
	(void) w;
	(void) h;
	return false;
#endif
}

static void present(void) {
#ifdef ARQ_NDS_GPU
	GfxTexture* target = gpu ? pictureTarget((int) shownW() * pictureScale(), (int) shownH() * pictureScale()) : NULL;
	if (target) {
		// The cursor goes over the 3D and captured texels too: on the engine on the bottom screen (row
		// 192 says which screen engine A is on, line by line), they're left out under the cursor's cross.
		static uint32_t info[386][256];
		if (lidClosed) {
			memset(info, 0, sizeof(info));
		} else {
			memcpy(info, video2d3dInfo(), sizeof(info));
		}
		if (cursorShown && (bottomAt.shown || (copyAt.shown && !copyIsTop))) {
			int const cx = cursorX >> 8, cy = cursorY >> 8;
			for (int y = cy - 6; y <= cy + 6; ++y) {
				if (y < 0 || y >= NDS_HEIGHT) {
					continue;
				}
				int const row = info[192][y] & 0x400000u ? 193 + y : y;
				for (int x = cx - 6; x <= cx + 6; ++x) {
					if (x >= 0 && x < NDS_WIDTH && (abs(x - cx) <= 1 || abs(y - cy) <= 1)) {
						info[row][x] = 0;
					}
				}
			}
		}
		static struct Gpu* imagesOn;
		if (imagesOn != gpu || imagesNewForGpu) {
			for (int i = 0; i < 2; ++i) {
				if (!gpuSetImage(gpu, i, images[i], imageW[i], imageH[i]) && log_cb) {
					log_cb(RETRO_LOG_WARN, "arqNDS: the GPU can't take the %s image\n", i ? "overlay" : "background");
				}
			}
			imagesOn = gpu;
			imagesNewForGpu = false;
		}
		int const top[3] = { topAt.shown ? topAt.x : -1, topAt.y, topAt.zoom };
		int const bottom[3] = { bottomAt.shown ? bottomAt.x : -1, bottomAt.y, bottomAt.zoom };
		int const copy[4] = { copyAt.shown ? copyAt.x : -1, copyAt.y, copyIsTop, copyAt.zoom };
		gpuPicture(gpu, target, pictureScale(), out, (int) outW, (int) outH, (const uint32_t (*)[256]) info, video2dSourceInfo(), video2dAffine(), top, bottom, copy,
		           rotation, seeThroughInset() ? insetUnder : NULL, seeThroughInset() ? insetAlpha : 256);
		// The frame's capture, for the pictures after this one.
		gpuCapture(gpu, video2dCapture());
		pictureGiven(target);
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, shownW() * (unsigned) pictureScale(), shownH() * (unsigned) pictureScale(), 0);
		return;
	}
#endif
	if (rotation) {
		// Screen Rotation: each shown pixel (u, v) from the layout's.
		static uint32_t turned[OUT_MAX_W * OUT_MAX_H];
		unsigned const w = shownW(), h = shownH();
		for (unsigned v = 0; v < h; ++v) {
			uint32_t* to = turned + (size_t) v * w;
			for (unsigned u = 0; u < w; ++u) {
				unsigned const x = rotation == 1 ? v : rotation == 2 ? outW - 1 - u : outW - 1 - v;
				unsigned const y = rotation == 1 ? outH - 1 - u : rotation == 2 ? outH - 1 - v : u;
				to[u] = out[(size_t) y * outW + x];
			}
		}
		if (!softwareShow(turned, w, h)) {
			video_cb(turned, w, h, w * sizeof(uint32_t));
		}
		return;
	}
	if (!pairPresent(out, outW, outH) && !softwareShow(out, outW, outH)) {
		video_cb(out, outW, outH, outW * sizeof(uint32_t));
	}
}

// For the standalone app on a device with two displays: where the screen shown first (the top one,
// or the bottom one while L2 has swapped them) and the other are in the picture, as fractions of its
// width and height. Only for the layouts that show both screens at the console's size, unturned.
bool arqNdsScreenParts(float firstPart[4], float secondPart[4]) {
	if (rotation != 0 || !topAt.shown || !bottomAt.shown || topAt.zoom != 1 || bottomAt.zoom != 1 || copyAt.shown || outW == 0 || outH == 0) {
		return false;
	}
	const struct Place* const first = swapped ? &bottomAt : &topAt;
	const struct Place* const second = swapped ? &topAt : &bottomAt;
	firstPart[0] = (float) first->x / outW, firstPart[1] = (float) first->y / outH;
	secondPart[0] = (float) second->x / outW, secondPart[1] = (float) second->y / outH;
	firstPart[2] = secondPart[2] = (float) NDS_WIDTH / outW;
	firstPart[3] = secondPart[3] = (float) NDS_HEIGHT / outH;
	return true;
}

// An image's pixel for the layout's pixel (x, y), the image stretched over the picture as shown
// (bilinear, alpha included).
static uint32_t imageAt(int which, int x, int y) {
	unsigned const sw = shownW(), sh = shownH();
	int const u = rotation == 1 ? (int) outH - 1 - y : rotation == 2 ? (int) outW - 1 - x : rotation == 3 ? y : x;
	int const v = rotation == 1 ? x : rotation == 2 ? (int) outH - 1 - y : rotation == 3 ? (int) outW - 1 - x : y;
	int const w = imageW[which], h = imageH[which];
	// The pixel's middle on the image, in 1/256 pixels.
	long fx = ((long) (2 * u + 1) * w * 128) / (long) sw - 128, fy = ((long) (2 * v + 1) * h * 128) / (long) sh - 128;
	fx = fx < 0 ? 0 : fx;
	fy = fy < 0 ? 0 : fy;
	int const x0 = (int) (fx >> 8), y0 = (int) (fy >> 8);
	int const x1 = x0 + 1 < w ? x0 + 1 : w - 1, y1 = y0 + 1 < h ? y0 + 1 : h - 1;
	unsigned const ax = (unsigned) (fx & 255), ay = (unsigned) (fy & 255);
	const uint32_t* const p = images[which];
	uint32_t const c00 = p[(size_t) y0 * w + x0], c10 = p[(size_t) y0 * w + x1], c01 = p[(size_t) y1 * w + x0], c11 = p[(size_t) y1 * w + x1];
	uint32_t result = 0;
	for (int shift = 0; shift < 32; shift += 8) {
		unsigned const top = ((c00 >> shift & 255) * (256 - ax) + (c10 >> shift & 255) * ax) >> 8;
		unsigned const bottom = ((c01 >> shift & 255) * (256 - ax) + (c11 >> shift & 255) * ax) >> 8;
		result |= ((top * (256 - ay) + bottom * ay) >> 8) << shift;
	}
	return result;
}

static uint32_t blendOver(uint32_t below, uint32_t over) {
	unsigned const a = over >> 24;
	uint32_t result = 0;
	for (int shift = 0; shift < 24; shift += 8) {
		unsigned const c = ((over >> shift & 255) * a + (below >> shift & 255) * (255 - a) + 127) / 255;
		result |= c << shift;
	}
	return result;
}

// The overlay at the layout's resolution, and the runs of it over the screens, which go over them each
// frame (a run: row, first pixel, pixel after the last).
static uint32_t overlayLaid[OUT_MAX_W * OUT_MAX_H];
static struct OverlayRun {
	uint16_t y, x0, x1;
} * overlayRuns;
static size_t overlayRunCount, overlayRunCapacity;

static bool showsScreen(int x, int y) {
	int sx, sy;
	return onScreen(&topAt, &bottomAt, x, y, &sx, &sy) || onScreen(&bottomAt, &topAt, x, y, &sx, &sy) ||
	       (copyAt.shown && x >= copyAt.x && y >= copyAt.y && x < copyAt.x + NDS_WIDTH * copyAt.zoom && y < copyAt.y + NDS_HEIGHT * copyAt.zoom);
}

// The space around the screens: black, or the background image, with the overlay image over it (with
// the Vulkan and OpenGL renderers, the GPU draws both, at their own resolution).
static void layOutImages(bool onGpu) {
	bool const background = images[0] && !onGpu, overlay = images[1] && !onGpu;
	overlayRunCount = 0;
	for (int y = 0; y < (int) outH; ++y) {
		uint32_t* row = out + (size_t) y * outW;
		for (int x = 0; x < (int) outW; ++x) {
			row[x] = background ? imageAt(0, x, y) & 0xFFFFFFu : 0;
		}
		if (!overlay) {
			continue;
		}
		uint32_t* laid = overlayLaid + (size_t) y * outW;
		int runStart = -1;
		for (int x = 0; x <= (int) outW; ++x) {
			bool inRun = false;
			if (x < (int) outW) {
				laid[x] = imageAt(1, x, y);
				bool const screen = showsScreen(x, y);
				if (!screen) {
					row[x] = blendOver(row[x], laid[x]);
				}
				inRun = screen && (laid[x] >> 24);
			}
			if (inRun && runStart < 0) {
				runStart = x;
			} else if (!inRun && runStart >= 0) {
				if (overlayRunCount == overlayRunCapacity) {
					size_t const more = overlayRunCapacity ? overlayRunCapacity * 2 : 1024;
					struct OverlayRun* grown = realloc(overlayRuns, more * sizeof(*grown));
					if (!grown) {
						return;
					}
					overlayRuns = grown;
					overlayRunCapacity = more;
				}
				overlayRuns[overlayRunCount++] = (struct OverlayRun) { (uint16_t) y, (uint16_t) runStart, (uint16_t) x };
				runStart = -1;
			}
		}
	}
}

// A screen into the layout with its console pixels z wide and high: each row made once, then copied.
static void enlarge(const uint32_t* restrict pixels, int atX, int atY, int z) {
	for (int y = 0; y < NDS_HEIGHT; ++y) {
		const uint32_t* const from = pixels + y * NDS_WIDTH;
		uint32_t* const restrict to = out + (size_t) (atY + y * z) * outW + atX;
		switch (z) {
		case 1:
			memcpy(to, from, NDS_WIDTH * sizeof(uint32_t));
			break;
		case 2:
			for (int x = 0; x < NDS_WIDTH; ++x) {
				to[x * 2] = to[x * 2 + 1] = from[x];
			}
			break;
		case 3:
			for (int x = 0; x < NDS_WIDTH; ++x) {
				to[x * 3] = to[x * 3 + 1] = to[x * 3 + 2] = from[x];
			}
			break;
		default:
			for (int x = 0; x < NDS_WIDTH; ++x) {
				to[x * 4] = to[x * 4 + 1] = to[x * 4 + 2] = to[x * 4 + 3] = from[x];
			}
			break;
		}
		for (int copy = 1; copy < z; ++copy) {
			memcpy(to + (size_t) copy * outW, to, (size_t) NDS_WIDTH * z * sizeof(uint32_t));
		}
	}
}

static void compose(void) {
	// The space around the screens is laid out when the layout changes; the screens cover the rest each
	// frame.
#ifdef ARQ_NDS_GPU
	bool const onGpu = gpu != NULL;
#else
	bool const onGpu = false;
#endif
	static unsigned clearedW, clearedH;
	static int clearedLayout = -1, clearedGap, clearedShape, clearedSizes, clearedZoom, clearedRotation;
	int const insetKey = smallZoom * 100000 + largeZoom * 10000 + insetLarge * 1000 + insetSmall * 100 + insetCorner;
	static bool clearedSwap, clearedOnGpu;
	if (layout != clearedLayout || gap != clearedGap || swapped != clearedSwap || outW != clearedW || outH != clearedH || shapeW * 100 + shapeH != clearedShape ||
	    sizes != clearedSizes || insetKey != clearedZoom || rotation != clearedRotation || onGpu != clearedOnGpu || imagesNew) {
		layOutImages(onGpu);
		imagesNew = false;
		clearedShape = shapeW * 100 + shapeH;
		clearedLayout = layout;
		clearedGap = gap;
		clearedSwap = swapped;
		clearedW = outW;
		clearedH = outH;
		clearedSizes = sizes;
		clearedZoom = insetKey;
		clearedRotation = rotation;
		clearedOnGpu = onGpu;
	}
	const struct {
		const struct Place* at;
		const uint32_t* pixels;
	} screens[2] = { { &topAt, lidClosed ? closedScreen : ndsPicture(nds, false) }, { &bottomAt, lidClosed ? closedScreen : ndsPicture(nds, true) } };
	// The large screen first, so an inset goes over it.
	int const firstDrawn = topAt.zoom >= bottomAt.zoom ? 0 : 1;
	for (int k = 0; k < 2; ++k) {
		int const s = k ? 1 - firstDrawn : firstDrawn;
		const struct Place* at = screens[s].at;
		if (!at->shown) {
			continue;
		}
		if (k == 1 && seeThroughInset()) {
			// A see-through inset: the large screen's pixels under it kept for the GPU, or mixed in here.
			int const w = NDS_WIDTH * at->zoom, h = NDS_HEIGHT * at->zoom;
			for (int y = 0; y < h; ++y) {
				memcpy(insetUnder + (size_t) y * w, out + (size_t) (at->y + y) * outW + at->x, (size_t) w * sizeof(uint32_t));
			}
			if (!onGpu) {
				uint32_t const a = (uint32_t) insetAlpha;
				for (int y = 0; y < h; ++y) {
					const uint32_t* from = screens[s].pixels + (y / at->zoom) * NDS_WIDTH;
					uint32_t* to = out + (size_t) (at->y + y) * outW + at->x;
					for (int x = 0; x < w; ++x) {
						uint32_t const c = from[x / at->zoom], b = to[x];
						uint32_t const rb = (((c & 0xFF00FFu) * a + (b & 0xFF00FFu) * (256 - a)) >> 8) & 0xFF00FFu;
						uint32_t const g = (((c & 0xFF00u) * a + (b & 0xFF00u) * (256 - a)) >> 8) & 0xFF00u;
						to[x] = 0xFF000000u | rb | g;
					}
				}
				continue;
			}
		}
		enlarge(screens[s].pixels, at->x, at->y, at->zoom);
	}
	// A Lua script's drawing, over each screen where it is.
	for (int s = 0; s < 2; ++s) {
		const uint32_t* const over = ndsScriptOverlay(s);
		const struct Place* at = screens[s].at;
		if (!over || !at->shown) {
			continue;
		}
		for (int y = 0; y < NDS_HEIGHT * at->zoom; ++y) {
			const uint32_t* from = over + (y / at->zoom) * NDS_WIDTH;
			uint32_t* to = out + (size_t) (at->y + y) * outW + at->x;
			for (int x = 0; x < NDS_WIDTH * at->zoom; ++x) {
				uint32_t const c = from[x / at->zoom], a = c >> 24;
				if (a) {
					uint32_t mixed = 0;
					for (int shift = 0; shift < 24; shift += 8) {
						mixed |= (((c >> shift & 255) * a + (to[x] >> shift & 255) * (255 - a)) / 255) << shift;
					}
					to[x] = mixed;
				}
			}
		}
	}
	if (copyAt.shown) {
		enlarge(screens[copyIsTop ? 0 : 1].pixels, copyAt.x, copyAt.y, copyAt.zoom);
	}
	drawCursor();
	if (images[1] && !onGpu) {
		for (size_t i = 0; i < overlayRunCount; ++i) {
			struct OverlayRun const r = overlayRuns[i];
			uint32_t* row = out + (size_t) r.y * outW;
			const uint32_t* laid = overlayLaid + (size_t) r.y * outW;
			for (int x = r.x0; x < r.x1; ++x) {
				row[x] = blendOver(row[x], laid[x]);
			}
		}
	}
}

// ---- Saves: files of their own in the frontend's save folder, written once the game has stopped
// writing for a second, and when it unloads.

static char savePaths[2][4096];
// The game's Lua script, beside its save.
static char scriptPath[4096];
// The game's connection settings from the firmware while online (online.h), kept for every game.
static char onlinePath[4096];
// The same for the built-in firmware, whose console has an address of its own there too.
static char onlineMadePath[4096];
// The homebrew SD card's image, which all homebrew shares as it would a flashcard's card.
static char sdPath[4096];
static uint32_t saveSeen, saveWritten, gbaSaveWritten;
static int saveQuiet;

static void writeFile(const char* path, const uint8_t* data, size_t size) {
	char temporary[4096 + 8];
	snprintf(temporary, sizeof(temporary), "%s.new", path);
	FILE* f = fopen(temporary, "wb");
	if (!f) {
		return;
	}
	bool const ok = fwrite(data, 1, size, f) == size;
	if (fclose(f) == 0 && ok) {
		remove(path);
		rename(temporary, path);
	} else {
		remove(temporary);
	}
}

static void writeSaves(void) {
	for (int which = 0; which < 2; ++which) {
		size_t size = 0;
		uint8_t* data = savePaths[which][0] ? ndsGetSave(nds, which, &size) : NULL;
		if (data && size) {
			writeFile(savePaths[which], data, size);
		}
		free(data);
	}
	// The GBA cartridge's backup goes back beside it, once the game has changed it.
	if (nds->gba && slot2SaveWrites(nds) != gbaSaveWritten) {
		size_t size = 0;
		uint8_t* data = ndsGetSave(nds, NDS_SAVE_GBA, &size);
		if (data && size) {
			writeFile(gbaSavePath, data, size);
		}
		free(data);
	}
	gbaSaveWritten = slot2SaveWrites(nds);
	saveWritten = ndsSaveWrites(nds);
}

static void watchSaves(void) {
	uint32_t const writes = ndsSaveWrites(nds);
	if (writes != saveSeen) {
		saveSeen = writes;
		saveQuiet = 0;
	} else if (writes != saveWritten && ++saveQuiet >= 60) {
		writeSaves();
	}
}

// The save file names: the game's name (without its folder and extension) in the save folder, or
// beside the game when the frontend gives none; .sav, and for a DSi title also .private.sav.
static void namesaves(const char* gamePath) {
	const char* folder = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder || !*folder) {
		folder = NULL;
	}
	const char* slash = strrchr(gamePath, '/');
#ifdef _WIN32
	const char* back = strrchr(gamePath, '\\');
	if (back && (!slash || back > slash)) {
		slash = back;
	}
#endif
	const char* name = slash ? slash + 1 : gamePath;
	char stem[1024];
	snprintf(stem, sizeof(stem), "%s", name);
	char* dot = strrchr(stem, '.');
	if (dot && dot != stem) {
		*dot = 0;
	}
	char dir[2048];
	if (folder) {
		snprintf(dir, sizeof(dir), "%s", folder);
	} else if (slash) {
		snprintf(dir, sizeof(dir), "%.*s", (int) (slash - gamePath), gamePath);
	} else {
		snprintf(dir, sizeof(dir), ".");
	}
	snprintf(savePaths[0], sizeof(savePaths[0]), "%s/%s.sav", dir, stem);
	snprintf(savePaths[1], sizeof(savePaths[1]), "%s/%s.private.sav", dir, stem);
	snprintf(sdPath, sizeof(sdPath), "%s/arqNDS SD card.img", dir);
	snprintf(scriptPath, sizeof(scriptPath), "%s/%s.lua", dir, stem);
	snprintf(onlinePath, sizeof(onlinePath), "%s/arqNDS online settings.bin", dir);
	snprintf(onlineMadePath, sizeof(onlineMadePath), "%s/arqNDS online console.bin", dir);
}

// ---- Loading

// A game in a .zip or .7z: a card's .nds (or .dsi, .srl, .ids), or a DSiware title as its content
// file, which is named by the content ID that the title's TMD gives for content 0.
static bool hasHex8Name(const char* name) {
	const char* slash = strrchr(name, '/');
	const char* base = slash ? slash + 1 : name;
	if (strlen(base) != 8) {
		return false;
	}
	for (int i = 0; i < 8; ++i) {
		char const c = base[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			return false;
		}
	}
	return true;
}

static uint8_t* readMember(const char* archive, const char* member, size_t* size) {
	char path[8192];
	snprintf(path, sizeof(path), "%s#%s", archive, member);
	void* data = NULL;
	int64_t length = 0;
	if (!file_archive_compressed_read(path, &data, NULL, &length) || length <= 0 || !data) {
		free(data);
		return NULL;
	}
	*size = (size_t) length;
	return data;
}

static uint8_t* readArchive(const char* archive, size_t* size) {
	struct string_list* list = file_archive_get_file_list(archive, NULL);
	if (!list) {
		return NULL;
	}
	const char* card = NULL;
	const char* tmd = NULL;
	const char* content = NULL;
	for (size_t i = 0; i < list->size; ++i) {
		const char* name = list->elems[i].data;
		if (!name) {
			continue;
		}
		if (!card && (arqHasExtension(name, "nds") || arqHasExtension(name, "dsi") || arqHasExtension(name, "srl") || arqHasExtension(name, "ids"))) {
			card = name;
		}
		const char* slash = strrchr(name, '/');
		const char* base = slash ? slash + 1 : name;
		if (!tmd && !strncasecmp(base, "tmd", 3)) {
			tmd = name;
		}
		if (!content && hasHex8Name(name)) {
			content = name;
		}
	}
	uint8_t* data = NULL;
	if (card) {
		data = readMember(archive, card, size);
	} else if (content) {
		// The TMD's first content record (at 1E4h) begins with the content ID, big-endian.
		size_t tmdSize = 0;
		uint8_t* t = tmd ? readMember(archive, tmd, &tmdSize) : NULL;
		const char* chosen = content;
		if (t && tmdSize >= 0x1E8) {
			uint32_t const id = (uint32_t) t[0x1E4] << 24 | (uint32_t) t[0x1E5] << 16 | (uint32_t) t[0x1E6] << 8 | t[0x1E7];
			char wanted[9];
			snprintf(wanted, sizeof(wanted), "%08x", id);
			for (size_t i = 0; i < list->size; ++i) {
				const char* name = list->elems[i].data;
				const char* slash = name ? strrchr(name, '/') : NULL;
				if (name && hasHex8Name(name) && !strcasecmp(slash ? slash + 1 : name, wanted)) {
					chosen = name;
					break;
				}
			}
		}
		free(t);
		data = readMember(archive, chosen, size);
	}
	string_list_free(list);
	return data;
}

static uint8_t* readGame(const char* path, size_t* size) {
	if (arqHasExtension(path, "zip") || arqHasExtension(path, "7z")) {
		return readArchive(path, size);
	}
	return arqReadFile(path, size);
}

// Each player's controls, the same: players after the first play with Shared Controls. A RetroPad
// with Analog is the same pad, for RetroArch's netplay, which carries the sticks only for that.
static void describeInput(void) {
#define D(id, text) { port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_##id, text }
	enum { EACH = 20 };
	static struct retro_input_descriptor pads[PLAYERS_MOST * EACH + 1];
	// The left stick is the Paddle's when it's in, else the D-pad's with Left Stick as D-Pad.
	unsigned const used = paddle ? EACH - 1 : stickDpad ? EACH : EACH - 2;
	for (unsigned port = 0; port < PLAYERS_MOST; ++port) {
		struct retro_input_descriptor const each[EACH] = {
			D(UP, "Up"), D(DOWN, "Down"), D(LEFT, "Left"), D(RIGHT, "Right"), D(A, "A"), D(B, "B"), D(X, "X"), D(Y, "Y"),
			D(L, guitar ? "Guitar Grip Red" : "L"), D(R, guitar ? "Guitar Grip Yellow" : "R"), D(START, "Start"), D(SELECT, "Select"),
			D(L2, guitar ? "Guitar Grip Green" : "Swap Screens"), D(R2, guitar ? "Guitar Grip Blue" : "Touch at the Cursor"),
			D(R3, "Touch at the Cursor"), D(L3, "Blow into the Microphone"),
			{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Cursor X" },
			{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Cursor Y" },
			{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, paddle ? "Paddle" : "D-Pad Left / D-Pad Right" },
			{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "D-Pad Up / D-Pad Down" },
		};
		memcpy(pads + port * used, each, used * sizeof(each[0]));
	}
#undef D
	memset(&pads[PLAYERS_MOST * used], 0, sizeof(pads[0]));
	environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*) pads);
	static const struct retro_controller_description types[] = {
		{ "RetroPad", RETRO_DEVICE_JOYPAD },
		{ "RetroPad with Analog", RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0) },
	};
	static const struct retro_controller_info ports[PLAYERS_MOST + 1] = {
		{ types, 2 }, { types, 2 }, { types, 2 }, { types, 2 }, { NULL, 0 },
	};
	environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*) ports);
}

static void describeMemory(void) {
	static struct retro_memory_descriptor descriptors[1];
	memset(descriptors, 0, sizeof(descriptors));
	descriptors[0].flags = RETRO_MEMDESC_SYSTEM_RAM;
	descriptors[0].ptr = nds->main;
	descriptors[0].start = 0x02000000;
	descriptors[0].len = nds->dsiMode ? SIZE_DSI_MAIN : SIZE_MAIN;
	struct retro_memory_map map = { descriptors, 1 };
	environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
}

// The console's clock starts at the frontend's local time, or with Clock Start on Fixed, at midnight
// on 1 January 2000 for every run alike.
// Starts the console: the game directly, or through the console's menu (Start From).
static void start(void) {
	if (optionIs(environ_cb, "arq_nds_start", "menu")) {
		if (ndsPowerOn(nds)) {
			return;
		}
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: the console menu needs bios7.bin, bios9.bin and firmware.bin, and isn't for DSi titles or homebrew, so the game starts directly\n");
		}
	}
	ndsReset(nds);
}

static int64_t localNow(void) {
	if (optionIs(environ_cb, "arq_nds_clock", "fixed")) {
		return 946684800;
	}
	time_t const now = time(NULL);
	struct tm local, utc;
#ifdef _WIN32
	local = *localtime(&now);
	utc = *gmtime(&now);
#else
	localtime_r(&now, &local);
	gmtime_r(&now, &utc);
#endif
	utc.tm_isdst = local.tm_isdst;
	return (int64_t) now + (int64_t) difftime(now, mktime(&utc));
}

static uint8_t* systemFile(const char* name, size_t* size) {
	return arqSystemFile(environ_cb, name, size);
}

bool retro_load_game(const struct retro_game_info* game) {
	if (!game || !game->path) {
		return false;
	}
	toldSide = 0;
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	bool dupe = false;
	canDupe = environ_cb(RETRO_ENVIRONMENT_GET_CAN_DUPE, &dupe) && dupe;
	askRenderer();
	size_t n9 = 0, n7 = 0, nf = 0, nr = 0;
	uint8_t* bios9 = systemFile("bios9.bin", &n9);
	uint8_t* bios7 = systemFile("bios7.bin", &n7);
	uint8_t* firmware = systemFile("firmware.bin", &nf);
	// What isn't there is built in (bios/): a DS game runs without the console's files.
	if ((!bios9 || !bios7 || !firmware) && log_cb) {
		log_cb(RETRO_LOG_INFO, "arqNDS: built in:%s%s%s\n", bios9 ? "" : " bios9.bin", bios7 ? "" : " bios7.bin", firmware ? "" : " firmware.bin");
	}
	snprintf(gamePath, sizeof(gamePath), "%s", game->path);
	// A plain file with no patch beside it stays on the card, mapped.
	bool mapped = !arqHasExtension(game->path, "zip") && !arqHasExtension(game->path, "7z") && !patchesBeside(game->path);
	uint8_t* rom = mapped ? cartMapFile(game->path, &nr) : NULL;
	if (!rom) {
		mapped = false;
		rom = readGame(game->path, &nr);
	}
	if (!rom || nr < 0x200) {
		free(bios9);
		free(bios7);
		free(firmware);
		free(rom);
		arqLoadError(environ_cb, log_cb, "arqNDS", "the game couldn't be read");
		return false;
	}
	// Soft patches: a .bps, .ups, .ips or .xdelta beside the game, named as it is. One made for another dump
	// of the game leaves it as it was.
	char patchName[256] = "";
	void* patched = rom;
	int const patches = mapped ? 0 : patchGame(game->path, &patched, &nr, patchName, sizeof(patchName));
	rom = patched;
	if (patches) {
		char text[320];
		if (patches < 0) {
			snprintf(text, sizeof(text), "%s doesn't fit this game, which runs unpatched", patchName);
		} else if (patches == 1) {
			snprintf(text, sizeof(text), "Patched");
		} else {
			snprintf(text, sizeof(text), "Patched with %d patches", patches);
		}
		say(text);
		if (log_cb) {
			log_cb(patches < 0 ? RETRO_LOG_WARN : RETRO_LOG_INFO, "arqNDS: %s\n", text);
		}
	}
	if (nr < 0x200) {
		free(bios9);
		free(bios7);
		free(firmware);
		free(rom);
		arqLoadError(environ_cb, log_cb, "arqNDS", "the patched game is too short to be one");
		return false;
	}
	// A DSi title, or a DSi-enhanced game the Console option puts on a DSi.
	dsiTitle = rom[0x12] == 3 || (rom[0x12] == 2 && optionIs(environ_cb, "arq_nds_console", "dsi"));
	if (dsiTitle && rom[0x12] == 2 && cartDsiPartMissing(rom, (uint32_t) nr)) {
		dsiTitle = false;
		say("This copy of the game lacks its DSi part, so it runs on the DS");
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: the game's DSi binaries are missing from this image; it runs on the DS\n");
		}
	}
	nds = ndsCreate();
	if (nds) {
		ndsSetFast(nds, fastMode());
		ndsSetLanguage(nds, language());
		struct NdsOwner const o = owner();
		ndsSetOwner(nds, &o);
		gbaPathFor(game->path);
		insertSlot2();
		if (!environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble)) {
			rumble.set_rumble_state = NULL;
		}
		rumbleSeen = 0;
		rumbling = false;
		memset(&micInterface, 0, sizeof(micInterface));
		micInterface.interface_version = RETRO_MICROPHONE_INTERFACE_VERSION;
		if (!environ_cb(RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE, &micInterface)) {
			memset(&micInterface, 0, sizeof(micInterface));
		}
		memset(&camera, 0, sizeof(camera));
		camera.caps = 1u << RETRO_CAMERA_BUFFER_RAW_FRAMEBUFFER;
		camera.width = 640;
		camera.height = 480;
		camera.frame_raw_framebuffer = cameraFrame;
		cameraAvailable = environ_cb(RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE, &camera) && camera.start;
	}
	bool const systemOk = nds && ndsLoadSystem(nds, bios9, n9, bios7, n7, firmware, nf);
	bool const encrypted = !bios7 && ndsNeedsBios7(rom, nr);
	bool ok = systemOk && (mapped ? ndsLoadGameMapped(nds, rom, nr) : ndsLoadGame(nds, rom, nr));
	free(bios9);
	free(bios7);
	free(firmware);
	if (!mapped) {
		free(rom);
	} else if (!systemOk) {
		cartUnmap(rom, nr);
	}
	if (!ok) {
		ndsDestroy(nds);
		nds = NULL;
		arqLoadError(environ_cb, log_cb, "arqNDS", "%s",
		             !systemOk ? "bios9.bin must be 4 KB, bios7.bin 16 KB and firmware.bin 256 KB"
		             : encrypted ? "this dump's secure area is encrypted: put bios7.bin in the system folder"
		             : "the game's header doesn't fit the file, so it can't be started");
		return false;
	}
	// A DSi title runs in DSi mode, with the DSi's own files.
	if (dsiTitle) {
		size_t d9 = 0, d7 = 0, df = 0, dn = 0;
		uint8_t* dsi9 = systemFile("dsi_bios9.bin", &d9);
		uint8_t* dsi7 = systemFile("dsi_bios7.bin", &d7);
		uint8_t* dsiFirmware = systemFile("dsi_firmware.bin", &df);
		uint8_t* dsiNand = systemFile("dsi_nand.bin", &dn);
		ok = dsi9 && dsi7 && dsiFirmware && dsiNand && dsiLoadSystem(nds, dsi9, d9, dsi7, d7, dsiFirmware, df, dsiNand, dn);
		free(dsi9);
		free(dsi7);
		free(dsiFirmware);
		free(dsiNand);
		if (!ok) {
			ndsDestroy(nds);
			nds = NULL;
			arqLoadError(environ_cb, log_cb, "arqNDS", "a DSi title, or a game on the DSi console, needs dsi_bios9.bin and dsi_bios7.bin (64 KB each), dsi_firmware.bin and dsi_nand.bin in the system folder");
			return false;
		}
	}
	nds->rtcBase = localNow();
	namesaves(game->path);
	for (int which = 0; which < 2; ++which) {
		size_t size = 0;
		uint8_t* data = arqReadFile(savePaths[which], &size);
		// Save Chip: a chip of that size, blank (erased, all FFh) or holding the save file's bytes, so a
		// file made with the wrong chip comes right by choosing the right one.
		static const struct OptionChoice chips[] = { { "eeprom-512", 512 }, { "eeprom-8k", 8 << 10 }, { "fram-32k", 32 << 10 },
			{ "eeprom-64k", 64 << 10 }, { "flash-256k", 256 << 10 }, { "flash-512k", 512 << 10 }, { "flash-1m", 1 << 20 },
			{ "flash-8m", 8 << 20 } };
		int const chip = which == 0 ? optionChoice(environ_cb, "arq_nds_save_chip", chips, sizeof(chips) / sizeof(chips[0]), 0) : 0;
		uint8_t* sized = chip && (!data || size != (size_t) chip) ? malloc((size_t) chip) : NULL;
		if (sized) {
			memset(sized, 0xFF, (size_t) chip);
			if (data) {
				memcpy(sized, data, size < (size_t) chip ? size : (size_t) chip);
			}
			if (ndsSetSave(nds, 0, sized, (size_t) chip)) {
				free(data);
				data = NULL;
			} else if (log_cb) {
				log_cb(RETRO_LOG_WARN, "arqNDS: this game's card can't take the Save Chip chosen, so Auto is used\n");
			}
			free(sized);
		}
		if (data && !ndsSetSave(nds, which, data, size)) {
			// Left alone rather than written over.
			if (log_cb) {
				log_cb(RETRO_LOG_WARN, "arqNDS: %s isn't a save this game can use, so it is left alone\n", savePaths[which]);
			}
			savePaths[which][0] = 0;
		}
		free(data);
	}
	if (ndsHasDldi(nds) && !ndsInsertSd(nds, sdPath) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqNDS: can't open or make the SD card %s\n", sdPath);
	}
	start();
	saveSeen = saveWritten = ndsSaveWrites(nds);
	gbaSaveWritten = slot2SaveWrites(nds);
	saveQuiet = 0;
	readLayout();
	readImages();
	swapped = false;
	lidClosed = lidComboHeld = false;
	arrange();
	describeInput();
	describeMemory();
	if (nds->dsiMode) {
		// A DSi state carries the eMMC sectors written since the title started, so it grows.
		uint64_t quirks = RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE;
		environ_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &quirks);
	}
#ifdef ARQ_NDS_GPU
	// A context the frontend made before the machine was there.
	if (gpu) {
		struct Gpu3dRenderer const renderer = gpuRenderer(gpu);
		gpu3dSetRenderer(nds, &renderer);
		video2dKeep3dInfo(nds, true);
	}
#endif
	if (log_cb) {
		log_cb(RETRO_LOG_INFO, "arqNDS: %s, %s\n", nds->dsiMode ? "DSi mode" : "DS mode", nds->fast ? "Fast" : "Exact");
	}
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type;
	(void) info;
	(void) num;
	return false;
}

// Local wireless (the Local Wireless option): Same Machine joins the channel file in the save folder (or
// the system folder) that every copy with it on shares; Together starts a second console linked on a
// channel of its own; Network Host takes copies on other machines in, Network Join joins one (the
// address in "arqNDS link address.txt" in the save folder, else the first host on the local network).
static const char* linkFolder(void) {
	const char* folder = NULL;
	if ((!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder || !*folder)
	    && (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &folder) || !folder || !*folder)) {
		folder = ".";
	}
	return folder;
}

static void localWireless(void) {
	static const struct OptionChoice modes[] = { { "off", 0 }, { "on", 1 }, { "together", 2 }, { "host", 3 }, { "join", 4 } };
	static int current, failed;
	int const want = optionChoice(environ_cb, "arq_nds_local_wireless", modes, sizeof(modes) / sizeof(modes[0]), 0);
	if (want == current && (want == 0 || linkJoined(nds))) {
		return;
	}
	if (current != want) {
		failed = 0;
	}
	if (current == 2 || want != current) {
		if (current == 2) {
			pairStop();
			// Back to this console's picture alone.
			geometryAgain = true;
		}
		linkLeave(nds);
	}
	current = want;
	if (!want || failed == want) {
		return;
	}
	const char* const folder = linkFolder();
	char path[1100], error[256] = "";
	bool ok = false;
	switch (want) {
	case 1:
		snprintf(path, sizeof(path), "%s/arqnds-local-wireless", folder);
		ok = linkJoin(nds, path, error, sizeof(error));
		break;
	case 2: {
#if !defined(_WIN32)
		snprintf(pair.saveDir, sizeof(pair.saveDir), "%s/arqNDS Together", folder);
		mkdir(pair.saveDir, 0755);
		snprintf(path, sizeof(path), "%s/arqnds-local-wireless", pair.saveDir);
		ok = linkJoin(nds, path, error, sizeof(error)) && pairStart(folder, error, sizeof(error));
#else
		ok = pairStart(folder, error, sizeof(error));
#endif
		if (!ok) {
			linkLeave(nds);
		}
		break;
	}
	case 3:
		ok = linkJoinNet(nds, true, NULL, 0, error, sizeof(error));
		break;
	case 4: {
		snprintf(path, sizeof(path), "%s/arqNDS link address.txt", folder);
		char address[256] = "auto";
		FILE* const f = fopen(path, "r");
		if (f) {
			if (fgets(address, sizeof(address), f)) {
				address[strcspn(address, " \r\n")] = 0;
			}
			fclose(f);
		}
		ok = linkJoinNet(nds, false, address[0] ? address : "auto", 0, error, sizeof(error));
		break;
	}
	}
	if (!ok) {
		failed = want;
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: local wireless: %s\n", error);
		}
		static char text[320];
		snprintf(text, sizeof(text), "Local wireless couldn't start: %s", error);
		struct retro_message message = { text, 300 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

// Online play: the access point while the option is on. The connection settings (the console's
// Wi-Fi Connection ID with them) come from their own file, and go back to it once a second when the
// game has changed them.
//
// An online server knows a console by its MAC address, and the built-in firmware's is the same in every
// copy, so all its players would share one account. Online, it gets one of its own, made the first time
// and kept in front of its settings, in a file apart from those of the user's own firmware.bin.
static struct {
	uint8_t mac[6];
	uint8_t settings[ONLINE_SETTINGS_SIZE];
} onlineKept;
static bool onlineMade;

static void keepOnlineSettings(void) {
	uint8_t const* const now = onlineSettings(nds);
	if (memcmp(now, onlineKept.settings, sizeof(onlineKept.settings))) {
		memcpy(onlineKept.settings, now, sizeof(onlineKept.settings));
		if (onlineMade) {
			writeFile(onlineMadePath, (const uint8_t*) &onlineKept, sizeof(onlineKept));
		} else {
			writeFile(onlinePath, onlineKept.settings, sizeof(onlineKept.settings));
		}
	}
}

// Before going online: the settings kept, and the built-in firmware's console's address.
static void loadOnlineSettings(void) {
	uint8_t* const now = onlineSettings(nds);
	onlineMade = !nds->dsiMode && !memcmp(nds->firmware + 0x36, firmwareMadeMac, sizeof(firmwareMadeMac));
	bool known = false;
	FILE* f = fopen(onlineMade ? onlineMadePath : onlinePath, "rb");
	if (f) {
		void* const to = onlineMade ? (void*) &onlineKept : (void*) onlineKept.settings;
		size_t const size = onlineMade ? sizeof(onlineKept) : sizeof(onlineKept.settings);
		known = fread(to, 1, size, f) == size;
		fclose(f);
	}
	if (known) {
		memcpy(now, onlineKept.settings, sizeof(onlineKept.settings));
	} else {
		memcpy(onlineKept.settings, now, sizeof(onlineKept.settings));
	}
	if (!onlineMade) {
		return;
	}
	if (!known) {
		// Nintendo's prefix, as the consoles' own, and three bytes of chance.
		memcpy(onlineKept.mac, firmwareMadeMac, sizeof(onlineKept.mac));
		f = fopen("/dev/urandom", "rb");
		if (!f || fread(onlineKept.mac + 3, 1, 3, f) != 3) {
			uint64_t const mixed = ((uint64_t) time(NULL) << 20 ^ (uint64_t) clock() ^ (uintptr_t) &f) * 0x9E3779B97F4A7C15;
			for (int i = 0; i < 3; ++i) {
				onlineKept.mac[3 + i] = (uint8_t) (mixed >> (40 + 8 * i));
			}
		}
		if (f) {
			fclose(f);
		}
	}
	firmwareSetMac(nds->firmware, onlineKept.mac);
}

// Offline again, the built-in firmware is as it was, the same in every copy (states, netplay).
static void leaveOnline(void) {
	keepOnlineSettings();
	onlineStop(nds);
	if (onlineMade) {
		firmwareSetMac(nds->firmware, firmwareMadeMac);
	}
}

static void online(void) {
	static int current, failed, frames;
	int const want = optionIs(environ_cb, "arq_nds_online", "wiimmfi") ? 1 : optionIs(environ_cb, "arq_nds_online", "system") ? 2 : 0;
	if (want != current && onlineOn(nds)) {
		leaveOnline();
	}
	if (!want || (want == current && onlineOn(nds))) {
		current = want;
		failed = want ? failed : 0;
		if (onlineOn(nds) && ++frames >= 60) {
			frames = 0;
			keepOnlineSettings();
		}
		return;
	}
	current = want;
	if (failed == want) {
		return;
	}
	loadOnlineSettings();
	char error[256];
	if (!onlineStart(nds, want == 1 ? ONLINE_WIIMMFI_DNS : "system", error, sizeof(error))) {
		if (onlineMade) {
			firmwareSetMac(nds->firmware, firmwareMadeMac);
		}
		failed = want;
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: online: %s\n", error);
		}
		char text[300];
		snprintf(text, sizeof(text), "Online play couldn't start: %s", error);
		struct retro_message message = { text, 300 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
		return;
	}
	keepOnlineSettings();
}

// Input movies (src/movie.c), for the app's Extras tab: what 0 stops one, 1 records one from now
// into path, 2 plays path's back. False, with why in error, when it couldn't start.
bool arqNdsMovie(int what, const char* path, char* error, size_t size) {
	if (!nds) {
		snprintf(error, size, "No game");
		return false;
	}
	if (what == 0) {
		ndsMovieStop(nds);
		return true;
	}
	return what == 1 ? ndsMovieRecord(nds, path, error, size) : ndsMoviePlay(nds, path, error, size);
}

int arqNdsMovieMode(void) {
	return nds ? ndsMovieMode(nds) : NDS_MOVIE_OFF;
}

// The Lua script: loaded when the option turns on (once: one that fails or stops waits for the option
// to go off and on again).
static void luaScript(void) {
	static bool tried;
	bool const want = optionIs(environ_cb, "arq_nds_lua", "on");
	if (!want) {
		if (ndsScripting) {
			ndsScriptStop();
		}
		tried = false;
		return;
	}
	if (tried) {
		return;
	}
	tried = true;
	char error[512];
	if (!ndsScriptLoad(nds, scriptPath, error, sizeof(error))) {
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: Lua script: %s\n", error);
		}
		struct retro_message message = { "The Lua script couldn't run (see the log)", 240 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

// The debugger: listening while the option is on and the interpreter runs.
static void debugger(void) {
	bool const want = optionIs(environ_cb, "arq_nds_debugger", "on") && !nds->fast;
	if (want == ndsDebugging) {
		return;
	}
	if (!want) {
		ndsDebugClose();
		return;
	}
	static bool failed;
	if (failed) {
		return;
	}
	char error[256];
	if (!ndsDebugListen(nds, 3333, error, sizeof(error))) {
		failed = true;
		if (log_cb) {
			log_cb(RETRO_LOG_WARN, "arqNDS: debugger: %s\n", error);
		}
		struct retro_message message = { "The debugger couldn't start", 240 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

// A movie played to its end says so; the player has the game from there.
static void movieEnded(void) {
	if (ndsMovieMode(nds) == NDS_MOVIE_ENDED) {
		char text[80];
		snprintf(text, sizeof(text), "Movie ended after %ld frames", ndsMovieFrame(nds));
		ndsMovieStop(nds);
		struct retro_message message = { text, 240 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

void retro_unload_game(void) {
	if (!nds) {
		return;
	}
	ndsMovieStop(nds);
	ndsScriptStop();
	if (onlineOn(nds)) {
		leaveOnline();
	}
	ndsDebugClose();
	pairStop();
	linkLeave(nds);
	if (ndsSaveWrites(nds) != saveWritten) {
		writeSaves();
	}
	if (rumbling && rumble.set_rumble_state) {
		rumble.set_rumble_state(0, RETRO_RUMBLE_STRONG, 0);
		rumble.set_rumble_state(0, RETRO_RUMBLE_WEAK, 0);
	}
	rumbling = false;
	micClose();
	cameraClose();
	if (frameSkip < 0) {
		struct retro_audio_buffer_status_callback status = { NULL };
		environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &status);
	}
	frameSkip = skipRun = 0;
	lastHidden = false;
#ifdef ARQ_NDS_GPU
	gpu3dSetRenderer(nds, NULL);
	video2dKeep3dInfo(nds, false);
#endif
	ndsDestroy(nds);
	nds = NULL;
}

void retro_reset(void) {
	if (nds) {
		// A movie holds the run from its state; a reset isn't in it.
		ndsMovieStop(nds);
		if (ndsSaveWrites(nds) != saveWritten) {
			writeSaves();
		}
		ndsSetLanguage(nds, language());
		struct NdsOwner const o = owner();
		ndsSetOwner(nds, &o);
		insertSlot2();
		describeInput();
		nds->rtcBase = localNow();
		start();
		rumbleSeen = 0;
		saveSeen = saveWritten = ndsSaveWrites(nds);
		gbaSaveWritten = slot2SaveWrites(nds);
	}
}

// ---- Running

void retro_run(void) {
	bool updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		optionsForget();
#if !defined(_WIN32)
		pair.updated = true;
#endif
	}
	bool const fast = fastMode();
	if (fast != nds->fast) {
		ndsSwitchFast(nds, fast);
	}
	input_poll_cb();
#ifdef ARQ_NDS_GPU
	if (device && hw.context_type != RETRO_HW_CONTEXT_NONE && hw.context_type != RETRO_HW_CONTEXT_VULKAN) {
		gfxGlForget(device);   // (the frontend drew in the same context since the last frame)
	}
#endif
	gpuApply();
	readLayout();
	readImages();
	unsigned const oldW = shownW(), oldH = shownH();
	static const struct OptionChoice smoothing[] = { { "none", SPU_INTERPOLATE_NONE }, { "linear", SPU_INTERPOLATE_LINEAR },
		{ "cosine", SPU_INTERPOLATE_COSINE }, { "cubic", SPU_INTERPOLATE_CUBIC }, { "gaussian", SPU_INTERPOLATE_GAUSSIAN } };
	spuSetInterpolation(nds, optionChoice(environ_cb, "arq_nds_interpolation", smoothing, sizeof(smoothing) / sizeof(smoothing[0]), SPU_INTERPOLATE_NONE));
	players = optionIs(environ_cb, "arq_nds_shared_controls", "everyone") ? PLAYERS_MOST : 1;
	readTouchButtons();
	bool const wantStick = !optionIs(environ_cb, "arq_nds_left_stick_dpad", "disabled");
	if (wantStick != stickDpad) {
		stickDpad = wantStick;
		describeInput();
	}
	localWireless();
	online();
	debugger();
	luaScript();
	movieEnded();
	bool const swap = !guitar && held(RETRO_DEVICE_ID_JOYPAD_L2);
	if (swap && !swapHeld) {
		swapped = !swapped;
	}
	swapHeld = swap;
	arrange();
	if (shownW() != oldW || shownH() != oldH || geometryAgain) {
		geometryAgain = false;
		tellSize(shownW() * (unsigned) pictureScale(), shownH() * (unsigned) pictureScale());
	}
	// KEYINPUT's bits (A B Select Start Right Left Up Down R L) and EXTKEYIN's (X Y), 0 when pressed.
	static const unsigned keyIds[10] = { RETRO_DEVICE_ID_JOYPAD_A, RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_SELECT,
		RETRO_DEVICE_ID_JOYPAD_START, RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_UP,
		RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_L };
	uint16_t keys = 0x3FF, ext = 0x3;
	// With the Guitar Grip, L2, L, R and R2 are its frets.
	int const keyCount = guitar ? 8 : 10;
	for (int i = 0; i < keyCount; ++i) {
		if (held(keyIds[i])) {
			keys &= (uint16_t) ~(1u << i);
		}
	}
	// Left Stick as D-Pad, unless the stick turns the Paddle: past half way presses that way.
	if (stickDpad && !paddle) {
		for (unsigned port = 0; port < players; ++port) {
			int const x = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
			int const y = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
			// Right, Left, Up and Down are KEYINPUT bits 4 to 7.
			keys &= (uint16_t) ~((x > 0x4000 ? 1u << 4 : 0) | (x < -0x4000 ? 1u << 5 : 0) | (y < -0x4000 ? 1u << 6 : 0) | (y > 0x4000 ? 1u << 7 : 0));
		}
	}
	if (guitar) {
		ndsSetGuitarFrets(nds, (held(RETRO_DEVICE_ID_JOYPAD_L2) ? 1u : 0) | (held(RETRO_DEVICE_ID_JOYPAD_L) ? 2u : 0)
		                           | (held(RETRO_DEVICE_ID_JOYPAD_R) ? 4u : 0) | (held(RETRO_DEVICE_ID_JOYPAD_R2) ? 8u : 0));
	}
	if (paddle) {
		// The left stick turns it up to 48 steps a frame (about two thirds of a turn a second), the
		// mouse 4 steps a pixel.
		int steps = 0;
		for (unsigned port = 0; port < players; ++port) {
			steps += input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) * 48 / 32768;
			steps += input_state_cb(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X) * 4;
		}
		ndsMovePaddle(nds, steps);
	}
	if (piano) {
		// A keyboard's two rows, as trackers lay out an octave.
		static const unsigned pianoKeys[13] = { RETROK_z, RETROK_s, RETROK_x, RETROK_d, RETROK_c, RETROK_v, RETROK_g, RETROK_b,
			RETROK_h, RETROK_n, RETROK_j, RETROK_m, RETROK_COMMA };
		unsigned held13 = 0;
		for (int i = 0; i < 13; ++i) {
			if (input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, pianoKeys[i])) {
				held13 |= 1u << i;
			}
		}
		ndsSetPianoKeys(nds, held13);
	}
	if (held(RETRO_DEVICE_ID_JOYPAD_X)) {
		ext &= ~1u;
	}
	if (held(RETRO_DEVICE_ID_JOYPAD_Y)) {
		ext &= ~2u;
	}
	// The lid: L3 and R3 together, which then neither blow nor touch.
	static const struct OptionChoice lids[] = { { "toggle", 1 }, { "hold", 2 }, { "off", 0 } };
	int const lidMode = optionChoice(environ_cb, "arq_nds_lid", lids, sizeof(lids) / sizeof(lids[0]), 1);
	lidCombo = lidMode && ((held(RETRO_DEVICE_ID_JOYPAD_L3) && held(RETRO_DEVICE_ID_JOYPAD_R3)) || (cursorMode && heldRaw(RETRO_DEVICE_ID_JOYPAD_START)));
	if (lidMode == 1 && lidCombo && !lidComboHeld) {
		lidClosed = !lidClosed;
	} else if (lidMode != 1) {
		lidClosed = lidCombo;
	}
	lidComboHeld = lidCombo;
	bool touching;
	int tx = 0, ty = 0;
	touch(&touching, &tx, &ty);
	ndsSetKeys(nds, keys, ext);
	const char* const sun = optionValue(environ_cb, "arq_nds_sunlight");
	ndsSetSunlight(nds, sun ? atoi(sun) : 0);
	ndsSetLid(nds, lidClosed);
	ndsSetTouch(nds, touching, tx, ty);
	micOpen();
	cameraUpdate();
	feedMicrophone(held(RETRO_DEVICE_ID_JOYPAD_L3) && !lidCombo);
	// Frames the frontend shows no one (bit 0 of GET_AUDIO_VIDEO_ENABLE off: run-ahead's, netplay's
	// replays) are left undrawn like Frame Skip's. Their sound goes only where the frontend wants it.
	int shown = 3;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &shown)) {
		shown = 3;
	}
	bool const hidden = !(shown & 1);
	readFrameSkip();
	const char* aa = optionValue(environ_cb, "arq_nds_anti_aliasing");
	gpu3dSetAntiAlias(!aa || strcmp(aa, "off"));
	bool skip = hidden;
	if (!hidden) {
		skip = frameSkip && skipAfter(skipRun);
		skipRun = skip ? skipRun + 1 : 0;
	}
	// The next frame is guessed from what this one does: right or wrong, the game runs the same. The
	// one after an unseen frame is drawn (its 3D is needed for a state, or for the seen frame); the one
	// after a seen frame that followed an unseen one is guessed unseen, as run-ahead goes.
	bool const skipNext = hidden ? false : (frameSkip && skipAfter(skipRun)) || lastHidden;
	lastHidden = hidden;
	ndsSkipFrame(nds, skip, skipNext);
	// Run-ahead's second copy of the core (bit 3) is there to take lag away.
	ndsLatePicture(!(shown & 8) && optionIs(environ_cb, "arq_nds_late_picture", "On"));
	pairControls = optionIs(environ_cb, "arq_nds_together_controls", "second");
	pairFrameStart();
	ndsRunFrame(nds);
	pairFrameEnd();
	updateRumble();
#ifdef ARQ_NDS_GPU
	if (gpu && !ndsPictureFresh()) {
		// An unseen frame's capture is made too, as a frame after it may show it.
		video2dSync(nds);
		gpuCapture(gpu, video2dCapture());
	}
#endif
	if (!ndsPictureFresh() && canDupe && shownW() == oldW && shownH() == oldH) {
		video_cb(NULL, shownW() * (unsigned) pictureScale(), shownH() * (unsigned) pictureScale(), 0);
	} else {
		compose();
		present();
	}
	if (nds->audioCount && (shown & 2)) {
		audio_batch_cb(nds->audio, (size_t) nds->audioCount);
	}
	watchSaves();
}

// ---- States

// A state is the machine's (ndsSaveState), then the stick's cursor: where it is and how long it stays
// shown, which go on from frame to frame like the machine. Then zeros up to the most a state can be
// (ndsStateRoom), as run-ahead and netplay keep one buffer. A DSi state grows with the eMMC sectors
// written since the title started. A state without the cursor (ndsrun's, or an older core's) leaves it
// where it is.
struct CursorState {
	char magic[4];
	int32_t x, y, shown, run;
};

static size_t stateRoom(void) {
	return ndsStateRoom(nds) + sizeof(struct CursorState);
}

size_t retro_serialize_size(void) {
	return nds ? stateRoom() : 0;
}

bool retro_serialize(void* data, size_t size) {
	if (!nds || !ndsSaveState(nds, data, size)) {
		return false;
	}
	size_t const used = ndsStateSize(nds);
	if (size - used < sizeof(struct CursorState)) {
		return false;
	}
	struct CursorState const cursor = { { 'c', 'u', 'r', '2' }, cursorX, cursorY, cursorShown, cursorRun };
	memcpy((uint8_t*) data + used, &cursor, sizeof(cursor));
	memset((uint8_t*) data + used + sizeof(cursor), 0, size - used - sizeof(cursor));
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	// Linked, a copy that went back in time would be out of step with the others (online, with the
	// servers); a movie being
	// recorded or played would take the frames run again as more.
	int const movie = nds ? ndsMovieMode(nds) : NDS_MOVIE_OFF;
	if (!nds || linkJoined(nds) || onlineOn(nds) || movie == NDS_MOVIE_RECORDING || movie == NDS_MOVIE_PLAYING
	    || !ndsLoadState(nds, data, size)) {
		return false;
	}
	size_t const used = ndsStateSize(nds);
	// cur1, before the Cursor Button, has no run.
	struct CursorState cursor = { { 0 }, 0, 0, 0, 0 };
	size_t const room = size - used;
	if (room >= sizeof(cursor) - sizeof(cursor.run)) {
		memcpy(&cursor, (const uint8_t*) data + used, room >= sizeof(cursor) ? sizeof(cursor) : sizeof(cursor) - sizeof(cursor.run));
		bool const two = !memcmp(cursor.magic, "cur2", 4) && room >= sizeof(cursor);
		if (two || !memcmp(cursor.magic, "cur1", 4)) {
			cursorX = cursor.x;
			cursorY = cursor.y;
			cursorShown = cursor.shown;
			cursorRun = two ? cursor.run : 0;
		}
	}
	// The lid as the state has it, so loading doesn't open or close it.
	lidClosed = nds->extKeys & 0x80;
	// The motor's count comes from the state: no rumble for the jump.
	rumbleSeen = ndsRumble(nds);
	return true;
}

// Action Replay DS codes (cheats.c); those it can't read are logged and left out.
void retro_cheat_reset(void) {
	if (nds) {
		ndsCheatsClear(nds);
	}
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	if (nds && !ndsCheatSet(nds, index, enabled, code) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqNDS: cheat %u isn't Action Replay DS codes (lines of two 8-digit hex words)\n", index);
	}
}

// The game's save is in files of the core's own (above); main RAM is there for achievements.
void* retro_get_memory_data(unsigned id) {
	return nds && id == RETRO_MEMORY_SYSTEM_RAM ? nds->main : NULL;
}

size_t retro_get_memory_size(unsigned id) {
	return nds && id == RETRO_MEMORY_SYSTEM_RAM ? (nds->dsiMode ? SIZE_DSI_MAIN : SIZE_MAIN) : 0;
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC;
}

// ---- The frontend

void retro_set_environment(retro_environment_t cb) {
	environ_cb = cb;
	struct retro_log_callback log;
	if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
		log_cb = log.log;
	}
	bool noGame = false;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
	touchButtonChoices();
	optionsGive(cb, &options);
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
	video_cb = cb;
}

void retro_set_audio_sample(retro_audio_sample_t cb) {
	(void) cb;
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
	audio_batch_cb = cb;
}

void retro_set_input_poll(retro_input_poll_t cb) {
	input_poll_cb = cb;
}

void retro_set_input_state(retro_input_state_t cb) {
	realInput = cb;
	input_state_cb = mainInput;
}

void retro_init(void) {
}

void retro_deinit(void) {
}

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "arqNDS";
	info->library_version = ARQ_NDS_VERSION;
	info->valid_extensions = "nds|dsi|srl|ids|zip|7z";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	avInfo(info, shownW() * (unsigned) pictureScale(), shownH() * (unsigned) pictureScale());
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	(void) port;
	(void) device;
}
