/*
 * Copyright (c) 2025 Huawei Device Co., Ltd.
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

#include "mock_permission.h"
#include <string>

namespace OHOS {
namespace PowerMgr {
class Permission {
public:
    static bool IsHap();
    static bool IsSystem();
    static bool IsPermissionGranted(const std::string& perm);
    static bool IsNativePermissionGranted(const std::string& perm);
    static int32_t GetCallerApiTargetVersion();
};

static bool g_mockIsHap = false;

void SetMockIsHap(bool value)
{
    g_mockIsHap = value;
}

bool Permission::IsHap()
{
    return g_mockIsHap;
}

bool Permission::IsSystem()
{
    return true;
}

bool Permission::IsPermissionGranted(const std::string& perm)
{
    return true;
}

bool Permission::IsNativePermissionGranted(const std::string& perm)
{
    return true;
}

int32_t Permission::GetCallerApiTargetVersion()
{
    return 0;
}
} // namespace PowerMgr
} // namespace OHOS
