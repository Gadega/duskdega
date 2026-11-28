#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dolphin/os.h>
#include <sys/memory.h>

uintptr_t OSBaseAddress = 0;
void* MEM1Start = nullptr;
void* MEM1End = nullptr;
u32 __OSFpscrEnableBits = 0;

namespace {
constexpr u32 MaxArenaBytes = 128 * 1024 * 1024;
constexpr u32 MinArenaBytes = 80 * 1024 * 1024;
// Left to the C++ runtime heap, which backs the GX FIFO recording and STL containers.
constexpr u32 RuntimeReserveBytes = 24 * 1024 * 1024;
constexpr u32 ArenaStep = 1024 * 1024;
u32 MainArenaBytes = 0;
}

void AuroraOSInitMemory() {
    sys_memory_info_t info{};
    u32 size = MaxArenaBytes;
    if (sys_memory_get_user_memory_size(&info) == 0 && info.available_user_memory > RuntimeReserveBytes) {
        const u32 budget = (info.available_user_memory - RuntimeReserveBytes) & ~(ArenaStep - 1);
        size = budget < size ? budget : size;
    }
    sys_addr_t address = 0;
    s32 result = -1;
    for (; size >= MinArenaBytes; size -= ArenaStep) {
        result = sys_memory_allocate(size, SYS_MEMORY_PAGE_SIZE_1M, &address);
        if (result == 0) {
            break;
        }
    }
    if (result != 0) {
        OSPanic(__FILE__, __LINE__, "PS3 MEM1 arena allocation failed (%#x, %u bytes available)", result,
                info.available_user_memory);
    }
    MainArenaBytes = size;
    std::printf("Dusklight PS3: %u MB arena (%u MB user memory was available)\n", size >> 20,
                info.available_user_memory >> 20);
    OSBaseAddress = address;
    MEM1Start = reinterpret_cast<void*>(OSBaseAddress);
    MEM1End = static_cast<u8*>(MEM1Start) + MainArenaBytes;
    std::memset(MEM1Start, 0, sizeof(OSBootInfo));
}

void AuroraFillBootInfo() {
    static_cast<OSBootInfo*>(MEM1Start)->memorySize = MainArenaBytes;
}

u32 OSGetPhysicalMemSize() {
    return MEM1Start ? static_cast<OSBootInfo*>(MEM1Start)->memorySize : 0;
}

void OSReport(const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
}

void OSPanic(const char* file, int line, const char* format, ...) {
    std::fprintf(stderr, "%s:%d: ", file, line);
    std::va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::abort();
}
