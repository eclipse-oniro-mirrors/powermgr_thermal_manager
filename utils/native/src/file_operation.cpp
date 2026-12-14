/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "file_operation.h"
#include "string_operation.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#include <sys/stat.h>
#include "bits/fcntl.h"
#include "errors.h"
#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
static std::mutex g_mutex;
// Set once rename() returns EACCES/EPERM: retrying it on every save only burns one extra temp
// write plus fsync on f2fs for a result that cannot change without a policy update.
static std::atomic<bool> g_renameUnsupported {false};
static std::atomic<int32_t> g_renameFailCount {0};
static std::atomic<int32_t> g_directFallbackCount {0};
static std::atomic<int32_t> g_atomicSuccessCount {0};

namespace {
int32_t WriteAndSync(FILE* stream, const std::string& buf)
{
    if (!buf.empty() && fwrite(buf.data(), 1, buf.size(), stream) != buf.size()) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fwrite failed");
        return ERR_INVALID_VALUE;
    }
    if (fflush(stream) != 0) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fflush failed");
        return ERR_INVALID_VALUE;
    }
    int32_t fd = fileno(stream);
    if (fd < ERR_OK || fsync(fd) != 0) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fsync failed");
        return ERR_INVALID_VALUE;
    }
    return ERR_OK;
}

// Non-atomic but durable: used only when the policy forbids the rename step. The loader
// validates the magic and degrades to the conservative level if a crash tore the file.
int32_t DirectWriteFallback(const std::string& path, const std::string& buf)
{
    FILE *direct = fopen(path.c_str(), "w");
    if (direct == nullptr) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fallback open failed, path=%{public}s",
            path.c_str());
        return ERR_INVALID_VALUE;
    }
    int32_t ret = WriteAndSync(direct, buf);
    if (fclose(direct) != 0 && ret == ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fallback fclose failed");
        ret = ERR_INVALID_VALUE;
    }
    if (ret != ERR_OK) {
        return ret;
    }
    g_directFallbackCount.fetch_add(1, std::memory_order_relaxed);
    THERMAL_HILOGW(COMP_SVC,
        "atomic write: direct write used, path=%{public}s", path.c_str());
    return ERR_OK;
}
} // namespace
int32_t FileOperation::CreateNodeDir(std::string dir)
{
    THERMAL_HILOGD(COMP_SVC, "Enter");
    if (access(dir.c_str(), 0) != ERR_OK) {
        int flag = mkdir(dir.c_str(), S_IRWXU | S_IRWXG | S_IROTH| S_IXOTH);
        if (flag == ERR_OK) {
            THERMAL_HILOGI(COMP_SVC, "Create directory successfully.");
        } else {
            THERMAL_HILOGE(COMP_SVC, "Fail to create directory, flag: %{public}d", flag);
            return flag;
        }
    } else {
        THERMAL_HILOGE(COMP_SVC, "This directory already exists.");
    }
    return ERR_OK;
}

int32_t FileOperation::CreateNodeFile(std::string filePath)
{
    if (access(filePath.c_str(), 0) != 0) {
        int32_t fd = open(filePath.c_str(), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR | S_IRGRP| S_IROTH);
        if (fd < ERR_OK) {
            THERMAL_HILOGE(COMP_SVC, "open failed to file. path=%{public}s", filePath.c_str());
            return fd;
        }
        fdsan_exchange_owner_tag(fd, 0, DOMAIN_SERVICE);
        fdsan_close_with_tag(fd, DOMAIN_SERVICE);
    } else {
        THERMAL_HILOGI(COMP_SVC, "the file already exists. path=%{public}s", filePath.c_str());
    }
    return ERR_OK;
}

int32_t FileOperation::WriteFile(std::string path, std::string buf, size_t size)
{
    FILE *stream = fopen(path.c_str(), "w+");
    if (stream == nullptr) {
        return ERR_INVALID_VALUE;
    }
    size_t ret = fwrite(buf.c_str(), strlen(buf.c_str()), 1, stream);
    if (ret == ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "ret=%{public}zu", ret);
    }
    int32_t state = fseek(stream, 0, SEEK_SET);
    if (state != ERR_OK) {
        fclose(stream);
        return state;
    }
    state = fclose(stream);
    if (state != ERR_OK) {
        return state;
    }
    return ERR_OK;
}

int32_t FileOperation::WriteFileAtomic(const std::string& path, const std::string& buf, size_t maxSize)
{
    if (path.empty()) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: empty path");
        return ERR_INVALID_VALUE;
    }
    if (buf.size() > maxSize) {
        THERMAL_HILOGE(COMP_SVC, "atomic write rejected, size=%{public}zu limit=%{public}zu",
            buf.size(), maxSize);
        return ERR_INVALID_VALUE;
    }

    // Policy already known to reject rename: skip the temp write entirely. Retrying it costs one
    // extra f2fs write plus fsync per suspend and can never succeed without a policy update.
    if (g_renameUnsupported.load(std::memory_order_acquire)) {
        const std::string staleTmp = path + ".tmp";
        (void)remove(staleTmp.c_str());
        return DirectWriteFallback(path, buf);
    }

    // The temp file must live in the same directory so that rename() stays on one filesystem.
    const std::string tmpPath = path + ".tmp";
    FILE *stream = fopen(tmpPath.c_str(), "w");
    if (stream == nullptr) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: open tmp failed, path=%{public}s", tmpPath.c_str());
        return ERR_INVALID_VALUE;
    }

    int32_t ret = WriteAndSync(stream, buf);

    if (fclose(stream) != 0 && ret == ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "atomic write: fclose failed");
        ret = ERR_INVALID_VALUE;
    }
    if (ret != ERR_OK) {
        (void)remove(tmpPath.c_str());
        return ret;
    }

    if (rename(tmpPath.c_str(), path.c_str()) != 0) {
        const int32_t err = errno;
        THERMAL_HILOGE(COMP_SVC, "atomic write: rename failed, path=%{public}s errno=%{public}d",
            path.c_str(), err);
        g_renameFailCount.fetch_add(1, std::memory_order_relaxed);
        if (err == EACCES || err == EPERM) {
            g_renameUnsupported.store(true, std::memory_order_release);
            // remove() needs file:unlink, which such a policy grants just as rarely; a failure
            // here only leaves a stale .tmp behind, so report it without failing the save.
            if (remove(tmpPath.c_str()) != 0) {
                THERMAL_HILOGW(COMP_SVC,
                    "atomic write: stale tmp left behind, path=%{public}s", tmpPath.c_str());
            }
            return DirectWriteFallback(path, buf);
        }
        (void)remove(tmpPath.c_str());
        return ERR_INVALID_VALUE;
    }

    g_atomicSuccessCount.fetch_add(1, std::memory_order_relaxed);

    // Persist the rename itself by fsync-ing the containing directory.
    size_t pos = path.find_last_of('/');
    std::string dir;
    if (pos == std::string::npos) {
        dir = ".";
    } else if (pos == 0) {
        dir = "/";
    } else {
        dir = path.substr(0, pos);
    }
    int32_t dirFd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirFd >= ERR_OK) {
        fdsan_exchange_owner_tag(dirFd, 0, DOMAIN_SERVICE);
        if (fsync(dirFd) != 0) {
            THERMAL_HILOGW(COMP_SVC, "atomic write: dir fsync failed, dir=%{public}s", dir.c_str());
        }
        fdsan_close_with_tag(dirFd, DOMAIN_SERVICE);
    }
    return ERR_OK;
}

bool FileOperation::IsAtomicRenameUnsupported()
{
    return g_renameUnsupported.load(std::memory_order_acquire);
}

int32_t FileOperation::GetAtomicRenameFailCount()
{
    return g_renameFailCount.load(std::memory_order_relaxed);
}

int32_t FileOperation::GetDirectFallbackCount()
{
    return g_directFallbackCount.load(std::memory_order_relaxed);
}

int32_t FileOperation::GetAtomicSuccessCount()
{
    return g_atomicSuccessCount.load(std::memory_order_relaxed);
}

int32_t FileOperation::ReadFile(const char *path, char *buf, size_t size)
{
    std::lock_guard<std::mutex> lck(g_mutex);
    int32_t ret = -1;

    int32_t fd = open(path, O_RDONLY, S_IRUSR | S_IRGRP | S_IROTH);
    if (fd < ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "open failed to file.");
        return fd;
    }
    fdsan_exchange_owner_tag(fd, 0, DOMAIN_SERVICE);

    ret = read(fd, buf, size);
    if (ret < ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "failed to read file.");
        fdsan_close_with_tag(fd, DOMAIN_SERVICE);
        return ret;
    }

    fdsan_close_with_tag(fd, DOMAIN_SERVICE);
    buf[(size > 0) ? (size - 1) : 0] = '\0';
    return ERR_OK;
}

int32_t FileOperation::ConvertInt(const std::string &value)
{
    int64_t result = 0;
    if (!StringOperation::ParseStrtollResult(value, result)) {
        return ERR_INVALID_VALUE;
    }
    return static_cast<int32_t>(result);
}
} // namespace PowerMgr
} // namespace OHOS