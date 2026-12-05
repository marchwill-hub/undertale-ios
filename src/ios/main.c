#include <loop.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "log.h"

void platformLog(const logType type, const char *format, va_list va) {
    const char* textPrefix = "";
    switch (type) {
        case LOG_TYPE_NORMAL:  break;
        case LOG_TYPE_WARNING: textPrefix = "Warning: "; break;
        case LOG_TYPE_ERROR:   textPrefix = "Error: "; break;
        case LOG_TYPE_DEBUG:   textPrefix = "Debug: "; break;
    }
    fputs(textPrefix, stderr);
    vfprintf(stderr, format, va);
}

int main(int argc, char* argv[]) {
    (void)argc;
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    // Hide the home indicator and require a second swipe for system gestures, so swiping on the D-pad doesn't leave the game
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    // Touches are handled by the on-screen controls, don't also turn them into mouse clicks
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");

    // data.win and the external audio files are copied into the app bundle. CMake/Xcode
    // may place them at the bundle root, in Resources/, or in Contents/Resources/, so
    // search each candidate and use the first directory that actually contains data.win.
    // The overlay file system roots at dirname(data.win), so the .dat/.ogg files must
    // sit in that same directory for audio to resolve.
    static char dataWinPath[2048];
    {
        const char* base = SDL_GetBasePath(); // trailing slash
        const char* candidates[] = {
            "%s",                      // bundle root
            "%sResources/",
            "%sContents/Resources/",
            "%s../Resources/",
        };
        bool found = false;
        for (size_t i = 0; i < sizeof(candidates)/sizeof(candidates[0]); i++) {
            char dir[1024];
            snprintf(dir, sizeof(dir), candidates[i], base);
            char candidate[1100];
            snprintf(candidate, sizeof(candidate), "%sdata.win", dir);
            if (access(candidate, F_OK) == 0) {
                snprintf(dataWinPath, sizeof(dataWinPath), "%sdata.win", dir);
                found = true;
                logInfo("iOS: data.win found at %s\n", dataWinPath);
                break;
            }
        }
        if (!found) {
            snprintf(dataWinPath, sizeof(dataWinPath), "%sdata.win", base);
            logError("iOS: data.win not found in the bundle (tried base+Resources variants); expected at %s\n", dataWinPath);
        }
    }

    // Saves go to the app's Documents folder, which is exposed in the Files app so saves can be copied to/from a PC
    static char saveFolder[1024];
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    if (documents == NULL) {
        logError("Could not resolve the Documents folder: %s\n", SDL_GetError());
        return 1;
    }
    snprintf(saveFolder, sizeof(saveFolder), "%s", documents);
    mkdir(saveFolder, 0755);

    CommandLineArgs args = {0};

    args.exitAtFrame = -1;
#ifdef ENABLE_VM_TRACING
    args.traceBytecodeAfterFrame = 0;
#endif
    args.speedMultiplier = 1.0;
    args.fastForwardSpeed = 0.0;
    args.osType = OS_WINDOWS;
    args.profilerFramesBetween = 0;
    args.loadType = DATAWINLOADTYPE_LOAD_IN_MEMORY_AHEAD_OF_TIME;
    args.renderer = MODERN_GL;
    args.dataWinPath = dataWinPath;
    args.saveFolder = saveFolder;

    int ret = loop(args, argv[0]);
    freeCommandLineArgs(&args);
    return ret;
}
