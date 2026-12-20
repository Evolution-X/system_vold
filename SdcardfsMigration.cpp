/*
 * SPDX-FileCopyrightText: Evolution X
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SdcardfsMigration.h"

#include "Utils.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>
#include <cutils/multiuser.h>
#include <private/android_filesystem_config.h>
#include <private/android_projectid_config.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

using android::base::StringPrintf;
using android::base::unique_fd;

namespace android {
namespace vold {

namespace {

constexpr const char* kPackagesList = "/data/system/packages.list";
constexpr const char* kMediaProviders[] = {
        "com.google.android.providers.media.module",
        "com.android.providers.media.module",
};

constexpr int kDirFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr int kFileFlags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
constexpr mode_t kDirMode = S_IRWXU | S_IRWXG | S_ISGID;
constexpr int kMaxDepth = 128;

struct Owner {
    uid_t uid;
    gid_t gid;
    // Project quota ID, or 0 to leave it alone
    uint32_t projectId;
};

struct Stats {
    size_t fixed = 0;
    size_t failed = 0;
};

struct DirCloser {
    void operator()(DIR* dir) const { closedir(dir); }
};
using DirPtr = std::unique_ptr<DIR, DirCloser>;

// Only touch what sdcardfs left behind; anything else already has an owner.
bool IsSdcardfsOwner(uid_t uid) {
    uid_t appId = multiuser_get_app_id(uid);
    return appId == AID_MEDIA_RW || appId == AID_MEDIA_OBB;
}

std::string MarkerPath(int userId) {
    return StringPrintf("/data/misc/vold/sdcardfs_migrated_%d", userId);
}

std::map<std::string, uid_t> ReadPackages(int userId) {
    std::map<std::string, uid_t> packages;
    std::string content;
    if (!android::base::ReadFileToString(kPackagesList, &content)) {
        PLOG(ERROR) << "Failed to read " << kPackagesList;
        return packages;
    }
    for (const auto& line : android::base::Split(content, "\n")) {
        auto fields = android::base::Split(line, " ");
        uid_t uid;
        if (fields.size() < 2 || !android::base::ParseUint(fields[1], &uid)) continue;
        packages[fields[0]] = multiuser_get_uid(userId, multiuser_get_app_id(uid));
    }
    return packages;
}

void SetProjectId(int fd, uint32_t projectId, bool isDir) {
    struct fsxattr fsx;
    // Project quota is optional, so failing to set it is not an error
    if (ioctl(fd, FS_IOC_FSGETXATTR, &fsx) != 0) return;
    fsx.fsx_projid = projectId;
    if (isDir) fsx.fsx_xflags |= FS_XFLAG_PROJINHERIT;
    ioctl(fd, FS_IOC_FSSETXATTR, &fsx);
}

// Works on an open fd, so an app can't swap the entry for a link to another file.
void FixOwner(int fd, const Owner& owner, Stats* stats) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        stats->failed++;
        return;
    }
    if (!IsSdcardfsOwner(st.st_uid)) return;

    bool isDir = S_ISDIR(st.st_mode);
    if (owner.projectId != 0) SetProjectId(fd, owner.projectId, isDir);

    // Change the owner last, as that's what marks the entry as done
    mode_t mode = isDir ? kDirMode : (st.st_mode & 0777) | S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP;
    if (fchmod(fd, mode) != 0 || fchown(fd, owner.uid, owner.gid) != 0) {
        // Don't flood the log if this fails for every file
        if (stats->failed++ < 10) PLOG(WARNING) << "Failed to fix owner";
        return;
    }
    stats->fixed++;
}

DirPtr OpenDir(unique_fd fd) {
    return DirPtr(android::base::Fdopendir(std::move(fd)));
}

// Fixes everything below the directory, but not the directory itself.
void FixChildren(unique_fd fd, const Owner& owner, Stats* stats, int depth) {
    DirPtr dir = depth < kMaxDepth ? OpenDir(std::move(fd)) : nullptr;
    if (dir == nullptr) {
        stats->failed++;
        return;
    }

    int parent = dirfd(dir.get());
    while (struct dirent* entry = readdir(dir.get())) {
        const char* name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

        struct stat st;
        if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) stats->failed++;
            continue;
        }

        bool isDir = S_ISDIR(st.st_mode);
        if (!isDir && (!S_ISREG(st.st_mode) || !IsSdcardfsOwner(st.st_uid))) continue;

        unique_fd child(TEMP_FAILURE_RETRY(openat(parent, name, isDir ? kDirFlags : kFileFlags)));
        if (child == -1) {
            if (errno != ENOENT) stats->failed++;
            continue;
        }
        FixOwner(child, owner, stats);
        if (isDir) FixChildren(std::move(child), owner, stats, depth + 1);
    }
}

// Fixes Android/data, Android/obb and Android/media, which hold one directory
// per package.
void FixAppDirs(const std::string& path, const std::map<std::string, uid_t>& packages,
                uid_t mediaUid, gid_t gid, uint32_t projectStart, bool isData, bool isMedia,
                Stats* stats) {
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), kDirFlags)));
    DirPtr dir = fd != -1 ? OpenDir(std::move(fd)) : nullptr;
    if (dir == nullptr) {
        PLOG(ERROR) << "Failed to open " << path;
        stats->failed++;
        return;
    }

    int parent = dirfd(dir.get());
    while (struct dirent* entry = readdir(dir.get())) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;

        unique_fd child(TEMP_FAILURE_RETRY(openat(parent, name.c_str(), kDirFlags)));
        // Plain files such as .nomedia
        if (child == -1) {
            if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP) stats->failed++;
            unique_fd file(TEMP_FAILURE_RETRY(openat(parent, name.c_str(), kFileFlags)));
            struct stat st;
            if (file != -1 && fstat(file, &st) == 0 && S_ISREG(st.st_mode)) {
                FixOwner(file, {mediaUid, gid, 0}, stats);
            }
            continue;
        }

        struct stat st;
        bool isOld = fstat(child, &st) == 0 && IsSdcardfsOwner(st.st_uid);

        // Leftovers of uninstalled apps go to the MediaProvider
        auto package = packages.find(name);
        uid_t appUid = package != packages.end() ? package->second : mediaUid;
        uint32_t projectId =
                package != packages.end() ? appUid - AID_APP_START + projectStart : 0;

        FixOwner(child, {appUid, gid, projectId}, stats);
        if (isOld) SetDefaultAcl(path + "/" + name, kDirMode, appUid, gid, {appUid});

        if (isData && projectId != 0) {
            // The cache has a project ID of its own
            Owner cacheOwner = {appUid, gid, appUid - AID_APP_START + PROJECT_ID_EXT_CACHE_START};
            unique_fd cache(TEMP_FAILURE_RETRY(openat(child, "cache", kDirFlags)));
            if (cache != -1) {
                FixOwner(cache, cacheOwner, stats);
                FixChildren(std::move(cache), cacheOwner, stats, 0);
            }
        }

        // Apps reach Android/media through the MediaProvider, so it owns the contents
        FixChildren(std::move(child), {isMedia ? mediaUid : appUid, gid, projectId}, stats, 0);
    }
}

void DoMigrate(const std::string& volumeRoot, int userId) {
    std::map<std::string, uid_t> packages = ReadPackages(userId);
    uid_t mediaUid = 0;
    for (const char* name : kMediaProviders) {
        auto it = packages.find(name);
        if (it != packages.end()) {
            mediaUid = it->second;
            break;
        }
    }
    if (mediaUid == 0) {
        LOG(ERROR) << "MediaProvider not found, not fixing sdcardfs owners";
        return;
    }

    LOG(INFO) << "Fixing sdcardfs owners in " << volumeRoot;
    Stats stats;
    std::string androidDir = volumeRoot + "/Android";
    FixAppDirs(androidDir + "/media", packages, mediaUid, AID_MEDIA_RW, PROJECT_ID_EXT_DATA_START,
               false /* isData */, true /* isMedia */, &stats);
    FixAppDirs(androidDir + "/data", packages, mediaUid, AID_EXT_DATA_RW,
               PROJECT_ID_EXT_DATA_START, true /* isData */, false /* isMedia */, &stats);
    FixAppDirs(androidDir + "/obb", packages, mediaUid, AID_EXT_OBB_RW, PROJECT_ID_EXT_OBB_START,
               false /* isData */, false /* isMedia */, &stats);

    // Everything else is shared storage, which belongs to the MediaProvider
    Owner shared = {mediaUid, AID_MEDIA_RW, 0};
    unique_fd fd(TEMP_FAILURE_RETRY(open(volumeRoot.c_str(), kDirFlags)));
    DirPtr dir = fd != -1 ? OpenDir(std::move(fd)) : nullptr;
    if (dir == nullptr) {
        PLOG(ERROR) << "Failed to open " << volumeRoot;
        return;
    }
    while (struct dirent* entry = readdir(dir.get())) {
        std::string name = entry->d_name;
        if (name == "." || name == ".." || name == "Android") continue;

        struct stat st;
        if (fstatat(dirfd(dir.get()), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        bool isDir = S_ISDIR(st.st_mode);
        if (!isDir && !S_ISREG(st.st_mode)) continue;

        unique_fd child(TEMP_FAILURE_RETRY(
                openat(dirfd(dir.get()), name.c_str(), isDir ? kDirFlags : kFileFlags)));
        if (child == -1) {
            if (errno != ENOENT) stats.failed++;
            continue;
        }
        FixOwner(child, shared, &stats);
        if (isDir) FixChildren(std::move(child), shared, &stats, 0);
    }

    LOG(INFO) << "Fixed " << stats.fixed << " sdcardfs owners in " << volumeRoot << ", "
              << stats.failed << " failed";
    // Try again on the next boot if something went wrong
    if (stats.failed == 0 && !android::base::WriteStringToFile("1", MarkerPath(userId))) {
        PLOG(ERROR) << "Failed to write " << MarkerPath(userId);
    }
}

}  // namespace

void MigrateSdcardfsOwners(const std::string& volumeRoot, int userId) {
    std::string marker = MarkerPath(userId);
    if (IsSdcardfsUsed()) {
        // New files get the old owners, so they need fixing if sdcardfs goes away again
        if (unlink(marker.c_str()) != 0 && errno != ENOENT) {
            PLOG(WARNING) << "Failed to remove " << marker;
        }
        return;
    }
    if (access(marker.c_str(), F_OK) == 0) return;

    static std::mutex lock;
    static std::set<int> started;
    {
        std::lock_guard<std::mutex> guard(lock);
        if (!started.insert(userId).second) return;
    }

    // There can be a lot of files, so don't hold up the mount
    std::thread(DoMigrate, volumeRoot, userId).detach();
}

}  // namespace vold
}  // namespace android
