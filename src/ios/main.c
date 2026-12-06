#include <loop.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <execinfo.h>
#include <pthread.h>
#include <time.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "log.h"

// ---------------------------------------------------------------------------
// File-based debug log. Written to the app's Documents folder (exposed in the
// Files app via UIFileSharingEnabled), so on-device diagnostics can be pulled
// without a Mac/Xcode. A signal handler dumps a backtrace here on a hard
// crash, and a heartbeat thread records liveness so a watchdog-kill (a hang
// that iOS force-terminates) can be located.
// ---------------------------------------------------------------------------
static FILE* g_debugLog = NULL;
static pthread_mutex_t g_logMutex = PTHREAD_MUTEX_INITIALIZER;

static const char* nowStr(char* buf, size_t n) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%H:%M:%S", &tm);
    return buf;
}

static void dbgLog(const char* fmt, ...) {
    va_list va;
    va_start(va, fmt);
    vfprintf(stderr, fmt, va);   // console / Xcode
    va_end(va);
    if (g_debugLog) {
        pthread_mutex_lock(&g_logMutex);
        char ts[16];
        fprintf(g_debugLog, "[%s] ", nowStr(ts, sizeof(ts)));
        va_start(va, fmt);
        vfprintf(g_debugLog, fmt, va);
        va_end(va);
        fflush(g_debugLog);
        pthread_mutex_unlock(&g_logMutex);
    }
}

static void openDebugLog(void) {
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    if (!documents) return;
    char path[1200];
    snprintf(path, sizeof(path), "%sMMXVN_debug.log", documents);
    g_debugLog = fopen(path, "a");
    if (!g_debugLog) return;
    char ts[32];
    fprintf(g_debugLog, "\n===== SESSION START %s =====\n", nowStr(ts, sizeof(ts)));
    fflush(g_debugLog);
}

// On a fatal signal: dump a backtrace to the log, then re-raise so a normal
// crash is still produced.
static void crashHandler(int sig) {
    char ts[32];
    if (g_debugLog) {
        pthread_mutex_lock(&g_logMutex);
        fprintf(g_debugLog, "\n*** FATAL signal %d at %s — backtrace: ***\n", sig, nowStr(ts, sizeof(ts)));
        void* frames[128];
        int n = backtrace(frames, 128);
        char** syms = backtrace_symbols(frames, n);
        if (syms) {
            for (int i = 0; i < n; i++) fprintf(g_debugLog, "  #%d %s\n", i, syms[i]);
            free(syms);
        } else {
            fprintf(g_debugLog, "  (backtrace_symbols failed; %d frames)\n", n);
        }
        fflush(g_debugLog);
        pthread_mutex_unlock(&g_logMutex);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

// Installed AFTER Butterscotch's own handler (called from loop.c) so this runs
// last on a fatal signal and gets to dump the backtrace first.
void iosInstallCrashHandlers(void) {
    signal(SIGSEGV, crashHandler);
    signal(SIGABRT, crashHandler);
    signal(SIGBUS,  crashHandler);
    signal(SIGILL,  crashHandler);
    signal(SIGTRAP, crashHandler);
    signal(SIGFPE,  crashHandler);
    signal(SIGSYS,  crashHandler);
}

// Liveness probe: if the app is force-killed (watchdog), the last heartbeat +
// the last init line bracket exactly where it stopped.
static void* heartbeatThread(void* arg) {
    (void)arg;
    for (int tick = 0; tick < 7200; tick++) {   // up to 2 hours
        sleep(1);
        if (tick % 5 == 0) dbgLog("hb alive tick=%d\n", tick);
    }
    return NULL;
}

void platformLog(const logType type, const char *format, va_list va) {
    const char* textPrefix = "";
    switch (type) {
        case LOG_TYPE_NORMAL:  break;
        case LOG_TYPE_WARNING: textPrefix = "Warning: "; break;
        case LOG_TYPE_ERROR:   textPrefix = "Error: "; break;
        case LOG_TYPE_DEBUG:   textPrefix = "Debug: "; break;
    }
    fputs(textPrefix, stderr);
    {
        va_list v; va_copy(v, va);
        vfprintf(stderr, format, v);
        va_end(v);
    }
    if (g_debugLog) {
        pthread_mutex_lock(&g_logMutex);
        fprintf(g_debugLog, "%s", textPrefix);
        va_list v; va_copy(v, va);
        vfprintf(g_debugLog, format, v);
        va_end(v);
        fflush(g_debugLog);
        pthread_mutex_unlock(&g_logMutex);
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    iosInstallCrashHandlers();

    // Ensure the Documents folder exists, then open the debug log (so even the
    // earliest failure is captured).
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    if (documents) {
        mkdir(documents, 0755);
    }
    openDebugLog();
    dbgLog("main: started\n");

    // Heartbeat thread (detects hangs / watchdog kills)
    pthread_t hb;
    if (pthread_create(&hb, NULL, heartbeatThread, NULL) == 0) {
        pthread_detach(hb);
    }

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
        dbgLog("main: SDL_GetBasePath() = %s\n", base ? base : "(null)");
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
            dbgLog("main: trying data.win at %s -> %s\n", candidate,
                   access(candidate, F_OK) == 0 ? "FOUND" : "no");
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
    if (documents == NULL) {
        logError("Could not resolve the Documents folder: %s\n", SDL_GetError());
        return 1;
    }
    snprintf(saveFolder, sizeof(saveFolder), "%s", documents);
    mkdir(saveFolder, 0755);

    dbgLog("main: calling loop() dataWinPath=%s saveFolder=%s\n", dataWinPath, saveFolder);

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
    dbgLog("main: loop() returned %d\n", ret);
    freeCommandLineArgs(&args);
    return ret;
}
