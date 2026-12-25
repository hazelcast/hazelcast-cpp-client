/*
 * Copyright (c) 2008-2025, Hazelcast, Inc. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifdef __linux__

#include <cstddef>
#include <cstring>

#include <link.h>

#include <gtest/gtest.h>

namespace {
// Sets the size of the thread-local storage of the client library, or of the
// program itself when the library is linked into it.
int
thread_local_size_of_client(struct dl_phdr_info* module, size_t, void* result)
{
    const bool is_program = module->dlpi_name[0] == '\0';
    const bool is_client =
      std::strstr(module->dlpi_name, "hazelcast-cpp-client") != nullptr;
    if (!is_program && !is_client) {
        return 0;
    }

    auto& largest = *static_cast<size_t*>(result);
    for (int i = 0; i < module->dlpi_phnum; ++i) {
        const auto& header = module->dlpi_phdr[i];
        if (header.p_type == PT_TLS && header.p_memsz > largest) {
            largest = header.p_memsz;
        }
    }
    return 0;
}
} // namespace

// Every thread of a process that loads the client has a copy of all its
// thread_local objects, also the threads of the application which never call
// the client. One std::mt19937 or std::random_device is 5,000 bytes.
TEST(thread_local_storage_test, client_adds_little_to_every_thread)
{
    size_t size = 0;
    dl_iterate_phdr(thread_local_size_of_client, &size);

    ASSERT_LT(size, 8 * 1024U);
}

#endif // __linux__
