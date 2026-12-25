# What the standalone app (Arqulators' app/) is for this core: its names, Android package, look and the
# games it opens. CMake writes them into app-info.h for the C code.
set(APP_ID arq_nds)
set(APP_NAME arqNDS)
set(APP_WORDMARK ARQNDS)
set(APP_ACCENT White)
set(APP_JAVA_PACKAGE org.arq_nds.app)
set(APP_JAVA_CLASS Arq_nds)
# Its version, and how it's built: the CMake option that turns it on, and its target.
set(APP_VERSION 1.4.1)
set(APP_BUILD_OPTION ARQ_NDS_APP)
set(APP_BUILD_TARGET arq_nds-app)
# For the desktop: what it is, and the files it opens.
set(APP_COMMENT "Nintendo DS and DSi emulator")
set(APP_MIME application/x-nintendo-ds-rom application/zip)
# Both screens, one over the other: the window is a multiple of that.
set(APP_WINDOW 256 384)
# The game list's files (archives too), and what's looked for inside an archive (the core reads
# archives itself, to find a DSiware title's content file by its TMD).
set(APP_EXTENSIONS nds dsi srl ids zip 7z)
set(APP_ARCHIVED nds dsi srl ids)
# The systems: each one's key (its folder setting is <key>_folder), name, and the folder names it's
# found by in the Games folder (its key and these, any case). The key is ROCKNIX's and ES-DE's folder.
set(APP_SYSTEMS nds)
set(APP_SYSTEM_nds "Nintendo DS" "nintendo ds" ds dsi "nintendo dsi" dsiware)
# The keyboard's default keys, as SDL names them (NONE for none), in libretro's order: B, Y, Select,
# Start, Up, Down, Left, Right, A, X, L, R, L2, R2, L3, R3. APP_BUTTON_NAMES names them in the menus,
# and APP_BUTTON_ORDER lists them by libretro's numbers. L2 swaps the screens; R2 and R3 touch at the
# stick's cursor (a mouse or touchscreen touches the bottom screen itself).
set(APP_KEYS Z A BACKSPACE RETURN UP DOWN LEFT RIGHT X S Q W TAB E NONE NONE)
set(APP_BUTTON_NAMES B Y Select Start "D-Pad Up" "D-Pad Down" "D-Pad Left" "D-Pad Right" A X L R "Swap Screens" "Touch at the Cursor" - "Touch at the Cursor")
# A, B, X, Y, Start, Select, the D-pad, L, R, then the screens and the cursor.
set(APP_BUTTON_ORDER 8 0 9 1 3 2 4 5 6 7 10 11 12 13 14 15)
# Help texts that name the console's buttons and what the app draws over its picture.
set(APP_HELP_SWAP "Off: B is the bottom button and A the right one. On: they swap, and X and Y.")
