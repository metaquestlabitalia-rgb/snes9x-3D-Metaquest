#pragma once

#include "screen.h"

#include <cstdint>
#include <string>
#include <vector>

namespace menu {

// What the player asked the menu to do this frame, beyond editing a value.
enum class Action { None, Recenter, SaveState, LoadState, LoadRom,
                    OpenFolder, UseFolder, GrantStorage, BindingsChanged,
                    SettingsReset, SaveGameLook, ForgetGameLook,
                    UpdateNow, OpenDownloadPage, RedoAutoLook };

void Toggle();

// Opens straight onto the ROM list, for starting up with nothing loaded.
void OpenRomList();

void Close();
bool IsOpen();

// One frame of navigation.  `vertical` is edge-triggered (-1 up, +1 down),
// `horizontal` is held (-1..1), `activate` is edge-triggered.
Action Update(vr::ScreenGeometry &screen, int vertical, float horizontal,
              bool activate, float delta_seconds);

// Which save slot the menu is pointing at.
int SelectedSlot();

// The ROMs the browser offers, and which one was chosen.
void SetRomList(std::vector<std::string> names);
const std::string &SelectedRom();

// The folder browser: where it is, what is under it, and where it wants to go.
void SetRomDir(std::string path);
void SetFolderList(std::string path, std::vector<std::string> subfolders);
const std::string &CurrentFolder();
const std::string &ChosenFolder();

// Whether the app may read folders outside its own directory.
void SetStorageAccess(bool granted);

// Whether this headset can show the room around the screen.
void SetPassthroughAvailable(bool available);

// 0 no game loaded, 1 the game uses the common look, 2 it has its own.
void SetGameLook(int state);

// A short notice shown in front of the screen while the menu is shut, for
// saving and loading from the pad.
void ShowNotice(const std::string &text);
void TickNotice(float delta_seconds);
bool NoticeVisible();
bool NoticeNeedsRedraw();
void DrawNotice(uint16_t *pixels, int width, int height);

// Where the app's own update stands, for the Update row: the values of
// updater::State, this build's number, the newest one, download percent.
void SetUpdateInfo(int state, int current, int latest, int progress);

// The "AUTO SETUP 3D" screen, shown while a game's demo is being studied;
// it takes the place of the notice and of the menu.
void SetBusy(bool busy, float progress);

// The language of every word on the menus: 0 English, 1 Italian.
void SetLanguage(int language);
int Language();
bool Busy();

// True when the pixels changed and the texture needs re-uploading.
bool NeedsRedraw();
void Draw(const vr::ScreenGeometry &screen, uint16_t *pixels, int width, int height);

} // namespace menu
