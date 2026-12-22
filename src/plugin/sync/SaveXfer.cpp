// SaveXfer implementation. See SaveXfer.h. Built for the VS2010 (v100) toolchain.

#define _CRT_SECURE_NO_WARNINGS 1

#include "SaveXfer.h"
#include "../CoopLog.h"
#ifndef KENSHICOOP_PROTOTEST
#include "../game/Engine.h" // engine::saveInfo (runtime save-path resolution)
#include "../net/NetLink.h"
#endif
#include "../../netproto/ContentHash.h" // fnv1aInit/Update (per-file CRC)

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace coop {
namespace savexfer {
namespace {

const unsigned long WATCH_POLL_MS      = 250;   // inventory poll cadence
const unsigned long WATCH_SETTLE_MS    = 1500;  // stable-for window = complete
const unsigned long WATCH_CHANGE_MS    = 30000; // no change within this = timeout
// Protocol 36 (blank-portraits session bug): the engine writes the squad
// portrait atlas (portraits_texture.png) as a late, separate step of the
// save. A folder can look settled - quick.save present, stable 1.5 s -
// before the atlas lands; declaring quiescence then ships/reloads a
// portrait-less save and the squad tab renders blank avatars. Hold the
// settled verdict for the portrait file up to this bound past arm; a save
// that GENUINELY never writes one (no squad portraits yet) still completes
// via the fallback, just later and with a warning.
const unsigned long WATCH_PORTRAIT_MS  = 10000; // bounded portrait-file wait

// Sender pacing: up to SEND_CHUNKS_PER_BURST x 4 KB chunks queued per
// SEND_BURST_MS window (~2.5 MB/s ceiling). save_probe measured the sync
// fixture at 3.7 MB / 35 files -> ~1.5 s in flight.
const unsigned long SEND_BURST_MS         = 50;
const unsigned int  SEND_CHUNKS_PER_BURST = 32;

// Join a folder and a child with exactly one separator.
std::string pathJoin(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    char last = a[a.size() - 1];
    if (last == '\\' || last == '/') return a + b;
    return a + "\\" + b;
}

// Paths are UTF-8 inside SaveXfer (and on the wire) and go to the Unicode file
// APIs: a translated game names platoon files with characters outside the ANSI
// code page (Turkish "Isimsizler_0.platoon" with a dotted capital I on a
// cp1252 system), which the ...A APIs cannot open - the transfer stalled at 1%.
// A string that is not valid UTF-8 (an ANSI path from the engine or the
// environment) is read in the ANSI code page instead.
std::wstring W(const std::string& s) {
    if (s.empty()) return std::wstring();
    UINT  cp = CP_UTF8;
    DWORD fl = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(cp, fl, s.c_str(), (int)s.size(), 0, 0);
    if (n <= 0) {
        cp = CP_ACP; fl = 0;
        n = MultiByteToWideChar(cp, fl, s.c_str(), (int)s.size(), 0, 0);
    }
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, fl, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
std::string U8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
    if (n <= 1) return std::string();
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, 0, 0);
    return s;
}
bool isDotEntry(const wchar_t* n) {
    return n[0] == L'.' && (n[1] == L'\0' || (n[1] == L'.' && n[2] == L'\0'));
}
DWORD attrsOf(const std::string& p) { return GetFileAttributesW(W(p).c_str()); }

// Sits in every save folder a transfer installed: the folder's inventory at that
// moment. While it still matches, the folder is only a copy of the host's save;
// anything else is the player's own and is never deleted. Local bookkeeping, so
// the walks below skip it (it is not streamed and not in the fingerprint).
const char RECV_MARK[] = "coop_received.txt";
bool isRecvMark(const wchar_t* n, int depth) {
    return depth == 0 && _wcsicmp(n, L"coop_received.txt") == 0;
}

// Recursive walk helper: accumulate count/bytes/latest-write. Depth-capped so
// a pathological symlink loop cannot hang the main thread.
void walkFolder(const std::string& folder, int depth, unsigned int* files,
                unsigned __int64* bytes, unsigned __int64* latest) {
    if (depth > 4) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(W(pathJoin(folder, "*")).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (isDotEntry(fd.cFileName)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            walkFolder(pathJoin(folder, U8(fd.cFileName)), depth + 1, files, bytes, latest);
        } else if (!isRecvMark(fd.cFileName, depth)) {
            ++*files;
            *bytes += ((unsigned __int64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            unsigned __int64 wt =
                ((unsigned __int64)fd.ftLastWriteTime.dwHighDateTime << 32) |
                fd.ftLastWriteTime.dwLowDateTime;
            if (wt > *latest) *latest = wt;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Recursive walk collecting RELATIVE file paths (UTF-8) + sizes (the transfer's
// file list). 'prefix' is the accumulated relative path ("" at the root).
struct XferFile { std::string rel; unsigned __int64 size; };
void collectFiles(const std::string& folder, const std::string& prefix, int depth,
                  std::vector<XferFile>* out) {
    if (depth > 4) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(W(pathJoin(folder, "*")).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (isDotEntry(fd.cFileName) || isRecvMark(fd.cFileName, depth)) continue;
        std::string name = U8(fd.cFileName);
        std::string rel = prefix.empty() ? name : prefix + "\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            collectFiles(pathJoin(folder, name), rel, depth + 1, out);
        } else if (rel.size() <= SAVE_PATH_MAX) {
            XferFile xf;
            xf.rel  = rel;
            xf.size = ((unsigned __int64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            out->push_back(xf);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Create every intermediate directory of 'fullPath' (a FILE path) that is
// missing. The staging root itself is created by onSaveBegin.
void ensureParentDirs(const std::string& fullPath) {
    for (size_t i = 0; i < fullPath.size(); ++i) {
        if (fullPath[i] == '\\' || fullPath[i] == '/') {
            if (i > 2) CreateDirectoryW(W(fullPath.substr(0, i)).c_str(), 0);
        }
    }
}

// Recursively delete a folder tree (staging cleanup / commit swap). Depth-
// capped like the walkers.
void removeTree(const std::string& folder, int depth) {
    if (depth > 6) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(W(pathJoin(folder, "*")).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (isDotEntry(fd.cFileName)) continue;
            std::string child = pathJoin(folder, U8(fd.cFileName));
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                removeTree(child, depth + 1);
            } else {
                std::wstring wc = W(child);
                SetFileAttributesW(wc.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(wc.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(W(folder).c_str());
}

// A rejected path must never escape the staging folder: reject absolute
// paths, drive letters and any ".." component.
bool relPathSafe(const char* p, unsigned int len) {
    if (len == 0 || len > SAVE_PATH_MAX) return false;
    if (p[0] == '\\' || p[0] == '/') return false;
    for (unsigned int i = 0; i < len; ++i) {
        if (p[i] == ':') return false;
        if (p[i] == '.' && i + 1 < len && p[i + 1] == '.') return false;
    }
    return true;
}

// ---- Sender state (host, main thread only) ------------------------------------
#ifndef KENSHICOOP_PROTOTEST

bool                  g_sendActive = false;
u32                   g_sendXferId = 0;      // monotonic per-host
std::string           g_sendName;
std::string           g_sendFolder;
std::vector<XferFile> g_sendFiles;
std::vector<u32>      g_sendCrcs;
unsigned int          g_sendFileIdx = 0;
unsigned __int64      g_sendOffset  = 0;     // within the current file
HANDLE                g_sendHandle  = INVALID_HANDLE_VALUE;
u32                   g_sendCurCrc  = 0;
unsigned __int64      g_sendTotalBytes = 0;
unsigned __int64      g_sendSentBytes  = 0;
unsigned long         g_sendStartTick  = 0;
unsigned long         g_sendLastBurst  = 0;
u32                   g_sendMask       = PEER_MASK_ALL; // joins receiving this transfer

void sendCloseFile() {
    if (g_sendHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_sendHandle);
        g_sendHandle = INVALID_HANDLE_VALUE;
    }
}

void sendAbort(const char* why) {
    char b[192];
    _snprintf(b, sizeof(b) - 1, "[save] XFER-ABORT id=%u %s", g_sendXferId, why);
    b[sizeof(b) - 1] = '\0'; coop::logErrLine(b);
    sendCloseFile();
    g_sendActive = false;
    g_sendFiles.clear();
    g_sendCrcs.clear();
}

#endif // !KENSHICOOP_PROTOTEST (sender state)

// ---- Receiver state (join, main thread only) -----------------------------------

bool             g_recvActive = false;
u32              g_recvXferId = 0;
std::string      g_recvName;
std::string      g_recvStaging;
u16              g_recvFileCount = 0;
unsigned __int64 g_recvTotalBytes = 0;
unsigned __int64 g_recvBytes = 0;
int              g_recvOpenIdx = -1;   // fileIdx of the open handle
HANDLE           g_recvHandle = INVALID_HANDLE_VALUE;
std::vector<u32> g_recvCrcs;           // incremental FNV per fileIdx
std::vector<u8>  g_recvSeen;           // fileIdx touched at least once
bool             g_recvHasQuick = false; // staging received a quick.save
bool             g_recvRefused  = false; // BEGIN refused (unsafe name); DONE reports FAILED
unsigned long    g_recvStartTick = 0;

// Scenario gate accessors' backing state.
u32 g_lastSentXferId  = 0;
int g_lastCommitResult = -1;
u32 g_commitSeq        = 0; // bumps on every DONE handled (protocol 32 latch)

void recvCloseFile() {
    if (g_recvHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_recvHandle);
        g_recvHandle = INVALID_HANDLE_VALUE;
    }
    g_recvOpenIdx = -1;
}

// ---- Quiescence watch state (main thread only) --------------------------------

bool          g_watchArmed   = false;
std::string   g_watchFolder;
unsigned long g_watchArmTick = 0;
unsigned long g_watchLastPoll = 0;
bool          g_watchChangeSeen = false;
unsigned long g_watchLastChange = 0;     // tick of the last observed change
unsigned int  g_watchBaseFiles  = 0;     // arm-time inventory (the change baseline)
unsigned __int64 g_watchBaseBytes  = 0;
unsigned __int64 g_watchBaseWrite  = 0;
unsigned int  g_watchCurFiles   = 0;
unsigned __int64 g_watchCurBytes = 0;

} // namespace

#ifdef KENSHICOOP_PROTOTEST
// Prototest seam: redirect the staging/commit root to a caller-owned temp dir
// so the receiver round-trip test never touches the user's real save folder.
static std::string g_testSaveRoot;
void setSaveRootForTest(const std::string& root) { g_testSaveRoot = root; }
#endif

std::string saveFolderFor(const std::string& name) {
    std::string root;
#ifdef KENSHICOOP_PROTOTEST
    if (!g_testSaveRoot.empty()) {
        root = g_testSaveRoot;
    } else {
        const char* lad = getenv("LOCALAPPDATA");
        root = pathJoin(lad ? lad : "", "kenshi\\save");
    }
#else
    char curGame[96], savePath[512];
    if (engine::saveInfo(curGame, sizeof(curGame), savePath, sizeof(savePath)) &&
        savePath[0] != '\0') {
        root = savePath;
    } else {
        const char* lad = getenv("LOCALAPPDATA");
        root = pathJoin(lad ? lad : "", "kenshi\\save");
    }
#endif
    // The engine/environment hand back an ANSI path; carry it as UTF-8 like
    // every other path in here.
    return pathJoin(U8(W(root).c_str()), name);
}

static bool endsWith(const std::string& s, const char* suffix) {
    size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool saveNameSafe(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (size_t i = 0; i < name.size(); ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || strchr("<>:\"/\\|?*", (int)c) != 0) return false;
    }
    char last = name[name.size() - 1];
    if (last == '.' || last == ' ') return false;
    if (endsWith(name, "__incoming") || endsWith(name, "__old")) return false;
    return true;
}

void recoverStrandedSave(const std::string& name) {
    if (!saveNameSafe(name)) return;
    std::string finalDir = saveFolderFor(name);
    std::string oldDir   = finalDir + "__old";
    if (attrsOf(oldDir) == INVALID_FILE_ATTRIBUTES) return;
    if (attrsOf(finalDir) != INVALID_FILE_ATTRIBUTES) {
        // The swap completed; only the backup removal was lost.
        removeTree(oldDir, 0);
        return;
    }
    bool moved = MoveFileExW(W(oldDir).c_str(), W(finalDir).c_str(),
                             MOVEFILE_WRITE_THROUGH) != 0;
    char b[224];
    _snprintf(b, sizeof(b) - 1, "[save] RECOVER %s stranded save '%s' from __old (err=%lu)",
              moved ? "restored" : "FAILED to restore", name.c_str(),
              moved ? 0ul : GetLastError());
    b[sizeof(b) - 1] = '\0';
    if (moved) coop::logLine(b); else coop::logErrLine(b);
}

void listSaves(std::vector<SaveListEntry>& out, unsigned int maxOut) {
    out.clear();
    const std::string root = saveFolderFor(""); // ends with a separator
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(W(root + "*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        const std::wstring nameW(fd.cFileName);
        const size_t n = nameW.size();
        if ((n > 10 && nameW.compare(n - 10, 10, L"__incoming") == 0) ||
            (n > 5 && nameW.compare(n - 5, 5, L"__old") == 0)) continue;
        WIN32_FILE_ATTRIBUTE_DATA qa;
        const std::wstring quick = W(root) + nameW + L"\\quick.save";
        if (!GetFileAttributesExW(quick.c_str(), GetFileExInfoStandard, &qa)) continue;
        char ansi[260];
        BOOL lossy = FALSE;
        int an = WideCharToMultiByte(CP_ACP, 0, nameW.c_str(), -1, ansi, sizeof(ansi), 0, &lossy);
        if (an <= 1 || lossy) continue; // Kenshi's own loader could not name it either
        SaveListEntry e;
        e.name      = ansi;
        e.display   = U8(nameW.c_str());
        e.writeTime = ((unsigned __int64)qa.ftLastWriteTime.dwHighDateTime << 32) |
                      qa.ftLastWriteTime.dwLowDateTime;
        std::vector<SaveListEntry>::iterator it = out.begin(); // newest first
        while (it != out.end() && it->writeTime >= e.writeTime) ++it;
        out.insert(it, e);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (out.size() > maxOut) out.resize(maxOut);
}

bool folderInventory(const std::string& folder, unsigned int* outFiles,
                     unsigned __int64* outBytes, unsigned __int64* outLatestWrite) {
    unsigned int files = 0;
    unsigned __int64 bytes = 0, latest = 0;
    DWORD attrs = attrsOf(folder);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        if (outFiles) *outFiles = 0;
        if (outBytes) *outBytes = 0;
        if (outLatestWrite) *outLatestWrite = 0;
        return false;
    }
    walkFolder(folder, 0, &files, &bytes, &latest);
    if (outFiles) *outFiles = files;
    if (outBytes) *outBytes = bytes;
    if (outLatestWrite) *outLatestWrite = latest;
    return true;
}

static u32 fingerprintOfFolder(const std::string& folder) {
    std::vector<XferFile> files;
    collectFiles(folder, "", 0, &files);
    if (files.empty() || files.size() > 4096) return 0;

    // Per-file content CRC (streamed - same fnv1a the transfer table uses).
    std::vector<unsigned int> crcs(files.size(), 0);
    std::vector<const char*>  paths(files.size(), (const char*)0);
    std::vector<unsigned char> buf(65536);
    for (size_t i = 0; i < files.size(); ++i) {
        paths[i] = files[i].rel.c_str();
        HANDLE h = CreateFileW(W(pathJoin(folder, files[i].rel)).c_str(), GENERIC_READ,
                               FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
        if (h == INVALID_HANDLE_VALUE) return 0; // unreadable = unknown
        unsigned int crc = fnv1aInit();
        DWORD got = 0;
        while (ReadFile(h, &buf[0], (DWORD)buf.size(), &got, 0) && got > 0)
            crc = fnv1aUpdate(crc, &buf[0], (unsigned int)got);
        CloseHandle(h);
        crcs[i] = crc;
    }
    return folderFingerprintOf(&paths[0], &crcs[0], (unsigned int)files.size());
}

u32 folderFingerprint(const std::string& name) {
    // A network-supplied name must never derive a path outside the save root
    // ("..\..\Documents" would fingerprint - and so probe - any folder).
    return saveNameSafe(name) ? fingerprintOfFolder(saveFolderFor(name)) : 0;
}

namespace {
// state: 0 = reading, 1 = done, 2 = dropped. Whoever moves it second frees the job.
struct FpJob { std::string folder; u32 fp; volatile LONG state; };
FpJob* g_fpJob = 0;

DWORD WINAPI fingerprintThread(LPVOID p) {
    FpJob* j = (FpJob*)p;
    if (!j->folder.empty()) j->fp = fingerprintOfFolder(j->folder);
    if (InterlockedCompareExchange(&j->state, 1, 0) == 2) delete j;
    return 0;
}
} // namespace

void beginFingerprint(const std::string& name) {
    dropFingerprint();
    g_fpJob = new FpJob();
    // The folder is resolved here: that asks the engine, so main thread only.
    if (saveNameSafe(name)) g_fpJob->folder = saveFolderFor(name);
    g_fpJob->fp = 0; g_fpJob->state = 0;
    HANDLE t = CreateThread(0, 0, &fingerprintThread, g_fpJob, 0, 0);
    if (t) CloseHandle(t);
    else   fingerprintThread(g_fpJob); // no thread: read it here
}

bool fingerprintReady(u32* out) {
    if (!g_fpJob || InterlockedCompareExchange(&g_fpJob->state, 1, 1) != 1) return false;
    *out = g_fpJob->fp;
    delete g_fpJob; g_fpJob = 0;
    return true;
}

void dropFingerprint() {
    if (g_fpJob && InterlockedCompareExchange(&g_fpJob->state, 2, 0) == 1) delete g_fpJob;
    g_fpJob = 0;
}

void armWatch(const std::string& name) {
    g_watchArmed      = true;
    g_watchFolder     = saveFolderFor(name);
    g_watchArmTick    = GetTickCount();
    g_watchLastPoll   = 0;
    g_watchChangeSeen = false;
    g_watchLastChange = 0;
    g_watchBaseFiles  = 0;
    g_watchBaseBytes  = 0;
    g_watchBaseWrite  = 0;
    g_watchCurFiles   = 0;
    g_watchCurBytes   = 0;
    folderInventory(g_watchFolder, &g_watchBaseFiles, &g_watchBaseBytes,
                    &g_watchBaseWrite);
    char b[640];
    _snprintf(b, sizeof(b) - 1,
              "[save] WATCH armed folder='%s' baseFiles=%u baseBytes=%I64u",
              g_watchFolder.c_str(), g_watchBaseFiles, g_watchBaseBytes);
    b[sizeof(b) - 1] = '\0'; coop::logLine(b);
}

bool watching() { return g_watchArmed; }

int tickWatch(unsigned int* outFiles, unsigned __int64* outBytes,
              unsigned long* outWaitedMs) {
    if (!g_watchArmed) return -1;
    unsigned long now = GetTickCount();
    if (outWaitedMs) *outWaitedMs = now - g_watchArmTick;
    if (outFiles) *outFiles = g_watchCurFiles;
    if (outBytes) *outBytes = g_watchCurBytes;
    if (g_watchLastPoll != 0 && now - g_watchLastPoll < WATCH_POLL_MS) return 0;
    g_watchLastPoll = now;

    unsigned int files = 0;
    unsigned __int64 bytes = 0, latest = 0;
    folderInventory(g_watchFolder, &files, &bytes, &latest);
    g_watchCurFiles = files;
    g_watchCurBytes = bytes;
    if (outFiles) *outFiles = files;
    if (outBytes) *outBytes = bytes;

    bool differsFromBase = (files != g_watchBaseFiles) ||
                           (bytes != g_watchBaseBytes) ||
                           (latest > g_watchBaseWrite);
    if (!g_watchChangeSeen) {
        if (differsFromBase) {
            g_watchChangeSeen = true;
            g_watchLastChange = now;
            // Track "still changing" from this new state onward.
            g_watchBaseFiles = files;
            g_watchBaseBytes = bytes;
            g_watchBaseWrite = latest;
        } else if (now - g_watchArmTick >= WATCH_CHANGE_MS) {
            g_watchArmed = false;
            return 2; // never saw the save land - existing content is the save
        }
        return 0;
    }
    if (differsFromBase) {
        g_watchLastChange = now;
        g_watchBaseFiles  = files;
        g_watchBaseBytes  = bytes;
        g_watchBaseWrite  = latest;
        return 0;
    }
    // Stable since the last change: complete once the settle window elapses
    // AND the folder holds a loadable core (quick.save).
    if (now - g_watchLastChange >= WATCH_SETTLE_MS) {
        DWORD qs = attrsOf(pathJoin(g_watchFolder, "quick.save"));
        if (qs != INVALID_FILE_ATTRIBUTES) {
            // Portrait gate (protocol 36): the atlas is written late; hold a
            // settled-looking folder for it (bounded) so the transferred /
            // reloaded save doesn't blank the squad-tab avatars.
            DWORD pt = attrsOf(pathJoin(g_watchFolder, "portraits_texture.png"));
            if (pt == INVALID_FILE_ATTRIBUTES &&
                now - g_watchArmTick < WATCH_PORTRAIT_MS)
                return 0; // keep watching; any write re-enters the change path
            if (pt == INVALID_FILE_ATTRIBUTES)
                coop::logLine("[save] WARN quiesced WITHOUT portraits_texture.png "
                              "(bounded wait expired; squad avatars may be blank)");
            g_watchArmed = false;
            return 1;
        }
    }
    return 0;
}

// ---- Sender (host) -------------------------------------------------------------
#ifndef KENSHICOOP_PROTOTEST

bool beginSend(NetLink& net, u32 localId, const std::string& name, u32 targetMask) {
    g_sendMask = targetMask;
    sendCloseFile();
    g_sendFiles.clear();
    g_sendCrcs.clear();
    g_sendActive = false;

    // Last line of defence: whatever the caller validated, only a plain save
    // name under the save root is ever read and streamed to a peer.
    if (!saveNameSafe(name)) {
        char b[160];
        _snprintf(b, sizeof(b) - 1, "[save] XFER-BEGIN refused: unsafe save name '%s'",
                  name.c_str());
        b[sizeof(b) - 1] = '\0'; coop::logErrLine(b);
        return false;
    }

    std::string folder = saveFolderFor(name);
    DWORD attrs = attrsOf(folder);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        char b[640];
        _snprintf(b, sizeof(b) - 1, "[save] XFER-BEGIN refused: no folder '%s'",
                  folder.c_str());
        b[sizeof(b) - 1] = '\0'; coop::logErrLine(b);
        return false;
    }
    collectFiles(folder, "", 0, &g_sendFiles);
    if (g_sendFiles.empty() || g_sendFiles.size() > 0xFFFF) {
        coop::logErrLine("[save] XFER-BEGIN refused: empty/oversized file list");
        g_sendFiles.clear();
        return false;
    }
    g_sendTotalBytes = 0;
    for (size_t i = 0; i < g_sendFiles.size(); ++i)
        g_sendTotalBytes += g_sendFiles[i].size;

    ++g_sendXferId;
    g_sendName      = name;
    g_sendFolder    = folder;
    g_sendFileIdx   = 0;
    g_sendOffset    = 0;
    g_sendCurCrc    = fnv1aInit();
    g_sendSentBytes = 0;
    g_sendStartTick = GetTickCount();
    g_sendLastBurst = 0;
    g_sendCrcs.assign(g_sendFiles.size(), 0);
    g_sendActive    = true;

    SaveBeginPacket bp;
    memset(&bp, 0, sizeof(bp));
    bp.type    = (u8)PKT_SAVE_BEGIN;
    bp.ownerId = localId;
    bp.xferId  = g_sendXferId;
    strncpy(bp.name, name.c_str(), sizeof(bp.name) - 1);
    bp.fileCount  = (u16)g_sendFiles.size();
    bp.totalBytes = g_sendTotalBytes;
    net.queueSaveBegin(bp, g_sendMask);

    char b[192];
    _snprintf(b, sizeof(b) - 1,
              "[save] XFER-BEGIN id=%u name='%s' files=%u bytes=%I64u",
              g_sendXferId, name.c_str(), (unsigned)g_sendFiles.size(),
              g_sendTotalBytes);
    b[sizeof(b) - 1] = '\0'; coop::logLine(b);
    return true;
}

bool sending() { return g_sendActive; }

bool tickSend(NetLink& net, u32 localId) {
    if (!g_sendActive) return false;
    unsigned long now = GetTickCount();
    if (g_sendLastBurst != 0 && now - g_sendLastBurst < SEND_BURST_MS) return false;
    g_sendLastBurst = now;

    unsigned char buf[SAVE_CHUNK_MAX];
    for (unsigned int c = 0; c < SEND_CHUNKS_PER_BURST; ++c) {
        if (g_sendFileIdx >= g_sendFiles.size()) break;
        const XferFile& xf = g_sendFiles[g_sendFileIdx];

        if (g_sendHandle == INVALID_HANDLE_VALUE) {
            g_sendHandle = CreateFileW(W(pathJoin(g_sendFolder, xf.rel)).c_str(),
                                       GENERIC_READ, FILE_SHARE_READ, 0,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
            if (g_sendHandle == INVALID_HANDLE_VALUE) {
                sendAbort("open failed (save changed mid-transfer?)");
                return false;
            }
            g_sendOffset = 0;
            g_sendCurCrc = fnv1aInit();
        }

        DWORD want = SAVE_CHUNK_MAX;
        if (xf.size - g_sendOffset < (unsigned __int64)want)
            want = (DWORD)(xf.size - g_sendOffset);
        DWORD got = 0;
        if (want > 0 && (!ReadFile(g_sendHandle, buf, want, &got, 0) || got != want)) {
            sendAbort("read failed (save changed mid-transfer?)");
            return false;
        }
        g_sendCurCrc = fnv1aUpdate(g_sendCurCrc, buf, (unsigned int)got);

        SaveFileHeader fh;
        fh.type    = (u8)PKT_SAVE_FILE;
        fh.ownerId = localId;
        fh.xferId  = g_sendXferId;
        fh.fileIdx = (u16)g_sendFileIdx;
        fh.pathLen = (u16)xf.rel.size();
        fh.offset  = (u32)g_sendOffset;
        fh.dataLen = (u16)got;
        net.queueSaveFile(fh, xf.rel.c_str(), buf, (unsigned int)got, g_sendMask);

        g_sendOffset    += got;
        g_sendSentBytes += got;
        if (g_sendOffset >= xf.size) {
            g_sendCrcs[g_sendFileIdx] = g_sendCurCrc;
            sendCloseFile();
            ++g_sendFileIdx;
        }
    }

    if (g_sendFileIdx >= g_sendFiles.size()) {
        SaveDoneHeader dh;
        dh.type      = (u8)PKT_SAVE_DONE;
        dh.ownerId   = localId;
        dh.xferId    = g_sendXferId;
        dh.fileCount = (u16)g_sendFiles.size();
        net.queueSaveDone(dh, g_sendCrcs.empty() ? 0 : &g_sendCrcs[0],
                          (unsigned int)g_sendCrcs.size(), g_sendMask);
        char b[176];
        _snprintf(b, sizeof(b) - 1,
                  "[save] XFER-SENT id=%u files=%u bytes=%I64u ms=%lu",
                  g_sendXferId, (unsigned)g_sendFiles.size(), g_sendSentBytes,
                  GetTickCount() - g_sendStartTick);
        b[sizeof(b) - 1] = '\0'; coop::logLine(b);
        g_lastSentXferId = g_sendXferId;
        g_sendActive = false;
        g_sendFiles.clear();
        return true;
    }
    return false;
}

#endif // !KENSHICOOP_PROTOTEST (sender)

u32 lastSentXferId()  { return g_lastSentXferId; }
int lastCommitResult() { return g_lastCommitResult; }
u32 commitSeq()        { return g_commitSeq; }
std::string lastCommitName() { return g_recvName; }

// Receive progress (join, for the F2 loading indicator).
bool             receiving()      { return g_recvActive; }
unsigned __int64 recvBytes()      { return g_recvBytes; }
unsigned __int64 recvTotalBytes() { return g_recvTotalBytes; }
u16              recvFileCount()  { return g_recvFileCount; }

static u32 g_lastAckXferId = 0;
static int g_lastAckOk     = -1;
void noteAck(u32 xferId, int ok) { g_lastAckXferId = xferId; g_lastAckOk = ok; }
u32  lastAckXferId() { return g_lastAckXferId; }
int  lastAckOk()     { return g_lastAckOk; }

#ifndef KENSHICOOP_PROTOTEST
void abortAll(const char* why) {
    if (g_watchArmed) {
        g_watchArmed = false;
        coop::logLine((std::string("[save] WATCH disarmed (") + why + ")").c_str());
    }
    if (g_sendActive) sendAbort(why);
}
#endif

// ---- Transfer queue (host) -------------------------------------------------------

void XferQueue::add(const std::string& name, u32 mask, bool fallback) {
    Job j;
    j.name = name; j.mask = mask; j.fallback = fallback;
    for (size_t i = 0; i < jobs_.size(); ++i) {
        if (_stricmp(jobs_[i].name.c_str(), name.c_str()) != 0) continue;
        j.mask |= jobs_[i].mask;
        j.fallback = j.fallback || jobs_[i].fallback;
        jobs_.erase(jobs_.begin() + i);
        break;
    }
    size_t at = jobs_.size();
    if (j.fallback) for (at = 0; at < jobs_.size() && jobs_[at].fallback; ) ++at;
    jobs_.insert(jobs_.begin() + at, j);
}

bool XferQueue::next(u32 peers, unsigned long now, Job* out) {
    for (size_t i = 0; i < jobs_.size(); ) {
        jobs_[i].mask &= peers;
        if (jobs_[i].mask == 0) { jobs_.erase(jobs_.begin() + i); continue; }
        if (jobs_[i].notBefore != 0 && (long)(now - jobs_[i].notBefore) < 0) { ++i; continue; }
        cur_ = jobs_[i];
        jobs_.erase(jobs_.begin() + i);
        *out = cur_;
        return true;
    }
    return false;
}

void XferQueue::interrupted() {
    if (!cur_.name.empty()) add(cur_.name, cur_.mask, cur_.fallback);
    cur_ = Job();
}

bool XferQueue::retry(Job j, unsigned long now) {
    if (j.mask == 0 || ++j.tries >= XFER_TRIES_MAX) return false;
    for (size_t i = 0; i < jobs_.size(); ++i) {
        if (_stricmp(jobs_[i].name.c_str(), j.name.c_str()) != 0) continue;
        jobs_[i].mask |= j.mask; // already waiting to go out: ride along
        jobs_[i].fallback = jobs_[i].fallback || j.fallback;
        if (jobs_[i].tries < j.tries) jobs_[i].tries = j.tries;
        return true;
    }
    j.notBefore = now + XFER_RETRY_MS;
    if (j.notBefore == 0) j.notBefore = 1;
    jobs_.insert(jobs_.begin(), j);
    return true;
}

bool XferQueue::aborted(unsigned long now) {
    Job j = cur_;
    cur_ = Job();
    return retry(j, now);
}

void XferQueue::sent(u32 xferId) {
    sent_[xferId] = cur_;
    cur_ = Job();
    while (sent_.size() > 8) sent_.erase(sent_.begin()); // ids only grow
}

bool XferQueue::failed(u32 xferId, u32 id, unsigned long now) {
    std::map<u32, Job>::iterator it = sent_.find(xferId);
    if (it == sent_.end() || !(it->second.mask & peerBit(id))) return false;
    it->second.mask &= ~peerBit(id); // one report per join
    Job j = it->second;
    j.mask = peerBit(id);
    return retry(j, now);
}

bool XferQueue::has(const std::string& name) const {
    if (_stricmp(cur_.name.c_str(), name.c_str()) == 0) return true;
    for (size_t i = 0; i < jobs_.size(); ++i)
        if (_stricmp(jobs_[i].name.c_str(), name.c_str()) == 0) return true;
    return false;
}

void XferQueue::dropPeer(u32 id) {
    const u32 keep = ~peerBit(id);
    for (size_t i = 0; i < jobs_.size(); ++i) jobs_[i].mask &= keep;
    cur_.mask &= keep;
    for (std::map<u32, Job>::iterator it = sent_.begin(); it != sent_.end(); ++it)
        it->second.mask &= keep;
}

void XferQueue::clear() { jobs_.clear(); sent_.clear(); cur_ = Job(); }

// ---- Receiver (join) -------------------------------------------------------------

void onSaveBegin(const SaveBeginPacket& b) {
    recvCloseFile();
    char name[sizeof(b.name) + 1];
    memcpy(name, b.name, sizeof(b.name));
    name[sizeof(b.name)] = '\0';

    g_recvName       = name;
    g_recvXferId     = b.xferId;
    g_recvFileCount  = b.fileCount;
    g_recvTotalBytes = b.totalBytes;
    g_recvBytes      = 0;
    g_recvStartTick  = GetTickCount();
    g_recvCrcs.assign(b.fileCount, fnv1aInit());
    g_recvSeen.assign(b.fileCount, 0);
    g_recvHasQuick   = false;
    g_recvRefused    = false;

    // An unsafe name never derives a path: saveFolderFor("") is the save ROOT,
    // and ".." or a separator escapes it. Nothing is staged; the matching DONE
    // reports FAILED so the host gets its NACK and the commit latch still moves.
    if (!saveNameSafe(g_recvName)) {
        g_recvActive  = false;
        g_recvRefused = true;
        g_recvStaging.clear();
        char eb[224];
        _snprintf(eb, sizeof(eb) - 1,
                  "[save] XFER-RECV REFUSED id=%u unsafe name='%s' (nothing staged)",
                  b.xferId, name);
        eb[sizeof(eb) - 1] = '\0'; coop::logErrLine(eb);
        return;
    }
    // Heal a crashed commit of this save before re-staging over it.
    recoverStrandedSave(g_recvName);
    g_recvStaging    = saveFolderFor(g_recvName + "__incoming");

    // A fresh staging folder: stale partials from an aborted transfer would
    // otherwise pollute the CRC verify.
    removeTree(g_recvStaging, 0);
    ensureParentDirs(pathJoin(g_recvStaging, "x")); // save root may not exist yet
    g_recvActive = (CreateDirectoryW(W(g_recvStaging).c_str(), 0) != 0) ||
                   (GetLastError() == ERROR_ALREADY_EXISTS);

    char lb[704];
    _snprintf(lb, sizeof(lb) - 1,
              "[save] XFER-RECV id=%u name='%s' files=%u bytes=%I64u staging='%s'%s",
              b.xferId, name, (unsigned)b.fileCount, b.totalBytes,
              g_recvStaging.c_str(), g_recvActive ? "" : " STAGING-FAILED");
    lb[sizeof(lb) - 1] = '\0'; coop::logLine(lb);
}

void onSaveFile(const SaveFileHeader& h, const char* path, const unsigned char* data) {
    if (!g_recvActive || h.xferId != g_recvXferId) return; // stale/aborted transfer
    if (h.fileIdx >= g_recvFileCount) return;
    if (!relPathSafe(path, h.pathLen)) {
        coop::logErrLine("[save] XFER chunk rejected: unsafe relative path");
        return;
    }

    if (g_recvOpenIdx != (int)h.fileIdx) {
        recvCloseFile();
        std::string rel(path, path + h.pathLen);
        std::string full = pathJoin(g_recvStaging, rel);
        ensureParentDirs(full);
        // CREATE_ALWAYS on the file's first chunk; OPEN_EXISTING when a later
        // chunk re-opens it (only happens after an interleave, which the
        // ordered channel + sequential sender never produce - belt/braces).
        g_recvHandle = CreateFileW(W(full).c_str(), GENERIC_WRITE, 0, 0,
                                   g_recvSeen[h.fileIdx] ? OPEN_EXISTING : CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, 0);
        if (g_recvHandle == INVALID_HANDLE_VALUE) {
            coop::logErrLine("[save] XFER chunk write-open FAILED");
            return;
        }
        g_recvOpenIdx = (int)h.fileIdx;
        g_recvSeen[h.fileIdx] = 1;
        if (_stricmp(rel.c_str(), "quick.save") == 0) g_recvHasQuick = true;
    }

    LONG hi = 0;
    SetFilePointer(g_recvHandle, (LONG)h.offset, &hi, FILE_BEGIN);
    DWORD wrote = 0;
    if (h.dataLen > 0) {
        if (!WriteFile(g_recvHandle, data, h.dataLen, &wrote, 0) || wrote != h.dataLen) {
            coop::logErrLine("[save] XFER chunk write FAILED");
            return;
        }
        g_recvCrcs[h.fileIdx] = fnv1aUpdate(g_recvCrcs[h.fileIdx], data, h.dataLen);
        g_recvBytes += h.dataLen;
    }
}

static void writeRecvMark(const std::string& folder) {
    unsigned int files = 0;
    unsigned __int64 bytes = 0, latest = 0;
    folderInventory(folder, &files, &bytes, &latest);
    char b[80];
    int n = _snprintf(b, sizeof(b), "%u %I64u %I64u", files, bytes, latest);
    HANDLE h = CreateFileW(W(pathJoin(folder, RECV_MARK)).c_str(), GENERIC_WRITE, 0, 0,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (h == INVALID_HANDLE_VALUE) return; // unmarked = kept as the player's own
    DWORD w = 0;
    WriteFile(h, b, (DWORD)n, &w, 0);
    CloseHandle(h);
}

static bool isReceivedCopy(const std::string& folder) {
    HANDLE h = CreateFileW(W(pathJoin(folder, RECV_MARK)).c_str(), GENERIC_READ,
                           FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    char b[80];
    DWORD got = 0;
    BOOL rd = ReadFile(h, b, sizeof(b) - 1, &got, 0);
    CloseHandle(h);
    if (!rd) return false;
    b[got] = '\0';
    unsigned int mf = 0, files = 0;
    unsigned __int64 mb = 0, ml = 0, bytes = 0, latest = 0;
    if (sscanf(b, "%u %I64u %I64u", &mf, &mb, &ml) != 3) return false;
    folderInventory(folder, &files, &bytes, &latest);
    return mf == files && mb == bytes && ml == latest;
}

// Where the player's own save 'finalDir' moves to; "" when every name is taken.
static std::string keepFolderFor(const std::string& finalDir) {
    for (int i = 1; i < 100; ++i) {
        char sfx[32];
        if (i == 1) strcpy(sfx, " (before co-op)");
        else        _snprintf(sfx, sizeof(sfx), " (before co-op %d)", i);
        if (attrsOf(finalDir + sfx) == INVALID_FILE_ATTRIBUTES) return finalDir + sfx;
    }
    return std::string();
}

int onSaveDone(const SaveDoneHeader& d, const u32* crcs,
               u16* outFiles, unsigned __int64* outBytes) {
    if (outFiles) *outFiles = 0;
    if (outBytes) *outBytes = 0;
    const bool refused = g_recvRefused && d.xferId == g_recvXferId;
    if (!refused && (!g_recvActive || d.xferId != g_recvXferId)) return 0;
    recvCloseFile();
    g_recvActive  = false;
    g_recvRefused = false;

    // Commit only a non-empty, complete, CRC-verified staging that holds the
    // file Kenshi loads. Anything less must leave the existing save alone: a
    // 0-file DONE used to pass (0 == 0, empty loop) and swap an EMPTY folder
    // over the join's save, then delete the backup.
    bool ok = !refused && g_recvFileCount > 0 && crcs != 0 &&
              d.fileCount == g_recvFileCount;
    unsigned int bad = 0;
    if (ok) {
        for (u16 i = 0; i < d.fileCount; ++i) {
            if (!g_recvSeen[i] || g_recvCrcs[i] != crcs[i]) { ++bad; ok = false; }
        }
    }

    if (ok && !g_recvHasQuick) ok = false; // complete but unloadable

    if (ok) {
        std::string finalDir = saveFolderFor(g_recvName);
        std::string oldDir   = finalDir + "__old";
        // A leftover __old is either a stranded real save (restore it) or a
        // finished swap's backup (drop it). If it survives recovery it may be
        // the ONLY copy - never delete it to make room; abort instead.
        recoverStrandedSave(g_recvName);
        if (attrsOf(oldDir) != INVALID_FILE_ATTRIBUTES) ok = false;
        // Commit: swap the staged folder over save/<name>/ - a previous host
        // copy is only removed AFTER the new one is in place, and the player's
        // own save of that name is kept under a new name.
        bool hadOld = false, keepOld = false;
        writeRecvMark(g_recvStaging);
        if (ok && attrsOf(finalDir) != INVALID_FILE_ATTRIBUTES) {
            keepOld = !isReceivedCopy(finalDir);
            if (keepOld) oldDir = keepFolderFor(finalDir);
            hadOld = !oldDir.empty() &&
                      (MoveFileExW(W(finalDir).c_str(), W(oldDir).c_str(),
                                  MOVEFILE_WRITE_THROUGH) != 0);
            if (!hadOld) ok = false;
        }
        if (ok && !MoveFileExW(W(g_recvStaging).c_str(), W(finalDir).c_str(),
                               MOVEFILE_WRITE_THROUGH)) {
            ok = false;
            if (hadOld) MoveFileExW(W(oldDir).c_str(), W(finalDir).c_str(),
                                    MOVEFILE_WRITE_THROUGH); // restore
        }
        if (ok && keepOld) {
            char kb[704];
            _snprintf(kb, sizeof(kb) - 1, "[save] KEPT your own save '%s' as '%s'",
                      g_recvName.c_str(), oldDir.c_str());
            kb[sizeof(kb) - 1] = '\0'; coop::logLine(kb);
        } else if (ok && hadOld) removeTree(oldDir, 0);
    }
    // Never leave a half-written loadable save. A refused BEGIN staged nothing
    // (empty path: removeTree("") would walk the CURRENT directory).
    if (!ok && !g_recvStaging.empty()) removeTree(g_recvStaging, 0);

    if (outFiles) *outFiles = ok ? g_recvFileCount : 0;
    if (outBytes) *outBytes = ok ? g_recvBytes : 0;

    char b[192];
    _snprintf(b, sizeof(b) - 1,
              "[save] XFER-%s id=%u name='%s' files=%u bytes=%I64u badCrc=%u ms=%lu",
              ok ? "COMMIT" : "FAILED", d.xferId, g_recvName.c_str(),
              (unsigned)g_recvFileCount, g_recvBytes, bad,
              GetTickCount() - g_recvStartTick);
    b[sizeof(b) - 1] = '\0';
    if (ok) coop::logLine(b); else coop::logErrLine(b);
    g_lastCommitResult = ok ? 1 : 0;
    ++g_commitSeq;
    return ok ? 1 : 0;
}

} // namespace savexfer
} // namespace coop
