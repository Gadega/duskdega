#include <bit>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <aurora/dvd.h>
#include <dolphin/dvd.h>
#include <dolphin/gx.h>
#include <dolphin/os.h>
#include <dolphin/pad.h>
#include <dolphin/vi.h>
#include <lv2/systime.h>
#include <unistd.h>

#include <aurora/aurora.h>
#include "app_files.hpp"
#include "lab.hpp"
#include "aurora_gx_fifo.hpp"
#include "reference_gx.h"
#include "dusk/main.h"
#include "dusk/version.hpp"
#include "global.h"
#include "JSystem/JFramework/JFWSystem.h"
#include "JSystem/JKernel/JKRMemArchive.h"
#include "JSystem/JUtility/JUTXfb.h"
#include "JSystem/J2DGraph/J2DOrthoGraph.h"
#include "JSystem/J2DGraph/J2DPicture.h"

static_assert(std::endian::native == std::endian::big);



#if DUSKLIGHT_PS3_RUN_GAME
int ps3_game_main();
#endif

namespace {
constexpr unsigned FrameCount = DUSKLIGHT_BOOTSTRAP_FRAMES;
static_assert(FrameCount >= 2);


}

extern "C" void ps3_profile_set_main_thread(void);
extern "C" void ps3_report_memory(void);
extern "C" void ps3_spujob_init(void);

int main(int argc, char** argv) {
    ps3_profile_set_main_thread();
    OSInit();
    PADInit();

    ps3::app::init(argc > 0 ? argv[0] : nullptr);
    ps3::lab::init();
    ps3_report_memory();
    {
        const std::string path = argc > 1 && argv[1] && argv[1][0] ? std::string(argv[1]) : ps3::app::findDiscImage();
        if (path.empty()) {
            const auto message = "Game file not found.\n\nCopy your Twilight Princess (USA) GameCube disc image (.rvz or .iso) into\n" +
                ps3::app::gameDirectory() + "/\nand start Dusklight again.";
            ps3::app::showFatalError(message.c_str());
            return 1;
        }
        std::printf("Dusklight PS3: using disc image %s\n", path.c_str());
        if (!aurora_dvd_open(path.c_str())) {
            const auto message = "Could not read the game file:\n" + path +
                "\n\nMake sure it is a Twilight Princess (USA) GameCube disc image and that the copy finished.";
            ps3::app::showFatalError(message.c_str());
            return 1;
        }
        dusk::version::init();
        DVDInit();
        DVDFileInfo file{};
        if (!DVDOpen("/str/Final/Release/COPYDATE", &file)) {
            std::puts("Dusklight PS3: could not open the startup metadata through DVDOpen");
            return 1;
        }
        std::vector<u8> metadata((file.length + 31) & ~31u);
        std::vector<u8> asyncMetadata(metadata.size());
        const auto bytes = DVDReadPrio(&file, metadata.data(), metadata.size(), 0, 2);
        struct Completion {
            OSMessageQueue queue{};
            OSMessage storage{};
            s32 bytes = DVD_RESULT_FATAL_ERROR;
        } completion;
        OSInitMessageQueue(&completion.queue, &completion.storage, 1);
        file.cb.userData = &completion;
        const auto queued = DVDReadAsyncPrio(&file, asyncMetadata.data(), asyncMetadata.size(), 0,
                                            [](s32 result, DVDFileInfo* info) {
                                                auto& done = *static_cast<Completion*>(info->cb.userData);
                                                done.bytes = result;
                                                OSSendMessage(&done.queue, &done, OS_MESSAGE_NOBLOCK);
                                            }, 2);
        const auto received = queued && OSReceiveMessage(&completion.queue, nullptr, OS_MESSAGE_BLOCK);
        DVDClose(&file);
        if (bytes <= 0 || !received || completion.bytes != bytes || metadata != asyncMetadata) {
            std::puts("Dusklight PS3: startup metadata read failed");
            return 1;
        }
        std::printf("Dusklight PS3: DVD API read %d startup metadata bytes from RVZ\n", bytes);
    }

    constexpr u32 Width = 640;
    constexpr u32 Height = 480;
    extern void* MEM1Start;
    if (!ps3_gx_start(MEM1Start, OSGetPhysicalMemSize())) {
        std::puts("Dusklight PS3: RSX initialization failed");
        return 1;
    }
#if DUSKLIGHT_PS3_RUN_GAME
    ps3_spujob_init();
    std::puts("Dusklight PS3: entering the game");
    return ps3_game_main();
#endif
    JFWSystem::setMaxStdHeap(1);
    JFWSystem::setSysHeapSize(32 * 1024 * 1024);
    JFWSystem::firstInit();
    if (!JFWSystem::getRootHeap() || !JFWSystem::getSystemHeap()) {
        std::puts("Dusklight PS3: JFramework could not initialize its boot heaps");
        return 1;
    }
    std::puts("Dusklight PS3: JFramework boot heaps initialized");
    JFWSystem::init();
    ps3::gx::submitRecording();
    std::puts("Dusklight PS3: JFramework boot services initialized");
    auto* const xfb = JUTXfb::createManager(nullptr, JUTXfb::UNK_2);
    VIWaitForRetrace();
    VIWaitForRetrace();
    const auto entry = DVDConvertPathToEntrynum("/res/Object/LogoUs.arc");
    if (entry < 0) {
        std::puts("Dusklight PS3: boot logo archive was not found");
        return 1;
    }
    JKRMemArchive archive(entry, JKRArchive::MOUNT_DIRECTION_HEAD);
    if (!archive.isMounted()) {
        std::puts("Dusklight PS3: JKernel could not mount the boot logo archive");
        return 1;
    }
    std::printf("Dusklight PS3: JKernel mounted LogoUs.arc with %u entries\n", archive.countFile());
    const auto* image = static_cast<const ResTIMG*>(archive.getIdxResource(4));
    if (!image) {
        std::puts("Dusklight PS3: the GameCube boot logo texture was not found");
        return 1;
    }
    J2DPicture logo(image);
    logo.setWhite(JUtility::TColor(220, 0, 0, 255));
    J2DOrthoGraph screen(0, 0, Width, Height, -1, 1);

    constexpr auto FrameUs = 1000000 / 30;
    auto deadline = sysGetSystemTime();
    for (unsigned frame = 0; frame < FrameCount; ++frame) {
        aurora_begin_frame();
        screen.setPort();
        GXSetCullMode(GX_CULL_NONE);
        GXSetZMode(false, GX_ALWAYS, false);
        logo.draw(117.0f, 154.0f, 376.0f, 104.0f, false, false, false);
        GXSetDispCopySrc(0, 0, Width, Height);
        GXSetDispCopyDst(Width, Height);
        GXSetCopyClear({255, 255, 255, 255}, 0xffffff);
        xfb->setDrawingXfbIndex(frame % 2);
        GXCopyDisp(xfb->getDrawingXfb(), true);
        xfb->setDrawnXfbIndex(xfb->getDrawingXfbIndex());
        VIWaitForRetrace();
        aurora_end_frame();
        deadline += FrameUs;
        const auto now = sysGetSystemTime();
        if (now < deadline) {
            usleep(deadline - now);
        }
    }
    ps3_gx_stop();
    const auto valid = ps3_gx_report();
    aurora_dvd_close();
    JFWSystem::shutdown();
    return valid ? 0 : 1;
}
