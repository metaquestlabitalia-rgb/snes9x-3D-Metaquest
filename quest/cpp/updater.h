#pragma once

#include <string>

struct android_app;

// Keeps the app up to date from its GitHub release, through the small Java
// class com.retro16vr.Updater shipped in the APK.
namespace updater {

enum class State { Idle, Checking, UpToDate, Available, Downloading, WaitingForPlayer,
                   CheckFailed, InstallFailed, NeedsPermission };

// Starts looking for a newer version, in the background.
void Check(android_app *app);

// Downloads the newer version and brings up the headset's install dialog.
void Install(android_app *app);

// Opens the download page in the browser: the last resort.
void OpenDownloadPage(android_app *app);

// Where things stand.  Cheap enough to call every frame.
State GetState(android_app *app);
int Latest(android_app *app);
int Progress(android_app *app);

// This build's version number.
int Current();

} // namespace updater
