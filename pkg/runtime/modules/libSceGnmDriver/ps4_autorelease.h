// SPDX-License-Identifier: GPL-2.0-or-later
// A scope that drains the Objective-C autorelease pool on macOS (what @autoreleasepool does), for
// plain C++ files that call into Objective-C++ code; nothing on other platforms.
#pragma once

#if defined(__APPLE__)
extern "C" {
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);
}
#endif

namespace ps4gnm {

class AutoreleasePool {
public:
#if defined(__APPLE__)
    AutoreleasePool() : pool_(objc_autoreleasePoolPush()) {}
    ~AutoreleasePool() { objc_autoreleasePoolPop(pool_); }
#else
    AutoreleasePool() {}
    ~AutoreleasePool() {}
#endif
    AutoreleasePool(const AutoreleasePool &) = delete;
    AutoreleasePool &operator=(const AutoreleasePool &) = delete;

private:
#if defined(__APPLE__)
    void *pool_;
#endif
};

} // namespace ps4gnm
