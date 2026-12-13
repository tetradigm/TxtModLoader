TxtModLoader — Universal .txt Mod Loader
==========================================

What is this?
-------------
TxtModLoader is a one-time drop-in mod loader DLL. Instead of compiling a new
C++ DLL for every game, you drop this DLL into a game folder and put simple
.txt mod files inside the "mods\" folder.

Quick Setup (3 Steps):
----------------------
1. Pick the right folder for your game:
   - Most modern Steam/PC games are 64-bit -> use "x64\version.dll"
   - Older games are 32-bit -> use "x86\version.dll"
   (Tip: If the game fails to start or says 0xc000007b, try the other one.)

2. Copy into your game's main folder (next to Game.exe):
   - version.dll  (from x64\ or x86\)
   - modloader.ini
   - mods\        (put your .txt mod files in here)

   Note on DLL name:
   "version.dll" works out of the box for most games. If a game doesn't load
   version.dll, copy the matching dedicated proxy DLL from "x64\" or "x86\"
   (do NOT rename version.dll):
     version.dll, winmm.dll, dinput8.dll, dxgi.dll, xinput1_3.dll,
     xinput1_4.dll, xinput9_1_0.dll, dsound.dll, msimg32.dll

3. Launch the game!
   - Check "modloader.log" in the game folder to see loaded mods or errors.

Useful Hotkeys:
---------------
- F10 : Open/hide the in-game Mod Menu GUI!
        (Automatically draws inside DX11, DX9, and OpenGL games, and opens a
        standalone popup window on other engines. Saves your settings to
        mods\mod_settings.ini automatically.)
- F5  : Hot-reload all .txt mods in-game without restarting!
- F9  : Open/hide the live Debug Console window.

How to Ask Antigravity to Make a Mod Using This Loader:
-------------------------------------------------------
In any new game project, just tell Antigravity:
  "Use my universal mod loader in <mod loader location> (read AI_MOD_GUIDE.md)
   and create a .txt mod for <Game Name> that does <what you want>."
