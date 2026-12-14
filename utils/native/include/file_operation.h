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

#ifndef FILE_OPERATION_H
#define FILE_OPERATION_H

#include <cstdint>
#include <iosfwd>

namespace OHOS {
namespace PowerMgr {
class FileOperation {
public:
    // Upper bound of a single atomically written file, see design doc AR-08 / AR-43.
    static constexpr size_t MAX_ATOMIC_FILE_SIZE = 4096;
    static int32_t CreateNodeDir(std::string dir);
    static int32_t CreateNodeFile(std::string filePath);
    static int32_t WriteFile(std::string path, std::string buf, size_t size);
    // Durable write: same-directory temp file -> fwrite -> fflush -> fsync -> rename -> dir fsync.
    // WriteFile() above is NOT atomic (no fsync, no temp+rename) and may leave a half-written file
    // after power loss, so snapshot persistence must use this one instead.
    static int32_t WriteFileAtomic(const std::string& path, const std::string& buf,
        size_t maxSize = MAX_ATOMIC_FILE_SIZE);
    static int32_t ReadFile(const char *path, char *buf, size_t size);
    static int32_t ConvertInt(const std::string &value);
    // Degradation observability: when the product SELinux policy grants create/write but not
    // rename/unlink on the data directory, WriteFileAtomic() falls back to a direct write.
    // That fallback is durable but not atomic, and without these accessors it is invisible to
    // dump because the save itself still succeeds.
    static bool IsAtomicRenameUnsupported();
    static int32_t GetAtomicRenameFailCount();
    static int32_t GetDirectFallbackCount();
    // Number of renames that actually succeeded; atomicWrite must not claim "ok" before one has.
    static int32_t GetAtomicSuccessCount();
};
} // namespace PowerMgr
} // namespace OHOS
#endif // FILE_OPERATION_H
