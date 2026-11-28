// GameCube memory card for the PS3 build, stored as PS3 system save data.
//
// The game sees one card in slot A holding its single save file (CARD_FILE_SIZE bytes plus the
// CARDStat that carries the banner and icon layout). The card lives in RAM; it is loaded from
// the PS3 save directory when the card is mounted and written back through cellSaveData when
// the game closes the file after writing, so each in-game save is one PS3 save operation and
// shows up in the XMB's Saved Data Utility.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <dolphin/card.h>
#include <sysutil/sysutil_savedata.h>

namespace {
constexpr char SaveDirectory[] = "DUSK00001-GZ2SAVE";
constexpr char CardImageName[] = "CARD.BIN";
constexpr u32 ImageMagic = 0x44534B43;  // 'DSKC'
constexpr u32 ImageVersion = 1;
constexpr s32 SectorSize = 0x2000;
constexpr s32 CardBlocks = 251;  // A 16 Mbit (251-block) card
constexpr s32 MaxFileBytes = 0x40000;

struct ImageHeader {
    u32 magic;
    u32 version;
    u32 exists;
    u32 length;
    CARDStat stat;
};

struct Card {
    bool loaded = false;
    bool exists = false;
    bool dirty = false;
    CARDStat stat{};
    std::vector<u8> data;
};

std::mutex cardMutex;
Card card;

alignas(32) u8 saveDataWorkBuffer[64 * 1024];

struct Transfer {
    std::vector<u8>* image;
    bool load;
    bool sawData;
    int fileCalls;
    s32 readBytes;
};

void describe(CellSaveDataSystemFileParam& param) {
    std::strncpy(param.title, "The Legend of Zelda: Twilight Princess", sizeof(param.title) - 1);
    std::strncpy(param.subTitle, "Dusklight PS3", sizeof(param.subTitle) - 1);
    std::strncpy(param.detail, "Memory Card Slot A (Twilight Princess save file)", sizeof(param.detail) - 1);
}

void onStat(CellSaveDataCBResult* result, CellSaveDataStatGet* get, CellSaveDataStatSet* set) {
    auto& transfer = *static_cast<Transfer*>(result->userdata);
    result->invalidMsg = nullptr;
    if (transfer.load) {
        transfer.sawData = get->isNewData == CELL_SAVEDATA_ISNEWDATA_NO;
        set->setParam = nullptr;
        set->reCreateMode = CELL_SAVEDATA_RECREATE_NO;
        set->indicator = nullptr;
        // Nothing saved yet: finish without reading.
        result->result = transfer.sawData ? CELL_SAVEDATA_CBRESULT_OK_NEXT : CELL_SAVEDATA_CBRESULT_OK_LAST;
        return;
    }
    describe(get->getParam);
    set->setParam = &get->getParam;
    set->reCreateMode = CELL_SAVEDATA_RECREATE_NO;
    set->indicator = nullptr;
    result->result = CELL_SAVEDATA_CBRESULT_OK_NEXT;
}

void onFile(CellSaveDataCBResult* result, CellSaveDataFileGet* get, CellSaveDataFileSet* set) {
    auto& transfer = *static_cast<Transfer*>(result->userdata);
    result->invalidMsg = nullptr;
    if (transfer.fileCalls++ != 0) {
        transfer.readBytes = static_cast<s32>(get->excSize);
        result->result = CELL_SAVEDATA_CBRESULT_OK_LAST;
        return;
    }
    set->fileOperation = transfer.load ? CELL_SAVEDATA_FILEOP_READ : CELL_SAVEDATA_FILEOP_WRITE;
    set->fileType = CELL_SAVEDATA_FILETYPE_NORMALFILE;
    set->fileName = const_cast<char*>(CardImageName);
    set->fileOffset = 0;
    set->fileSize = static_cast<unsigned int>(transfer.image->size());
    set->fileBufSize = static_cast<unsigned int>(transfer.image->size());
    set->fileBuf = transfer.image->data();
    result->result = CELL_SAVEDATA_CBRESULT_OK_NEXT;
}

CellSaveDataSetBuf workBuffer() {
    CellSaveDataSetBuf buffer{};
    buffer.dirListMax = 0;
    buffer.fileListMax = 4;
    buffer.bufSize = sizeof(saveDataWorkBuffer);
    buffer.buf = saveDataWorkBuffer;
    return buffer;
}

void loadFromSaveData() {
    std::vector<u8> image(sizeof(ImageHeader) + MaxFileBytes);
    Transfer transfer{&image, true, false, 0, 0};
    auto buffer = workBuffer();
    const int rc = cellSaveDataAutoLoad2(CELL_SAVEDATA_VERSION_CURRENT, SaveDirectory,
                                         CELL_SAVEDATA_ERRDIALOG_NONE, &buffer, onStat, onFile, 0,
                                         &transfer);
    card.loaded = true;
    if (rc != CELL_SAVEDATA_RET_OK || !transfer.sawData) {
        std::printf("Dusklight PS3: no PS3 save data yet (0x%08x), starting with an empty card\n",
                    static_cast<unsigned>(rc));
        return;
    }
    ImageHeader header;
    if (transfer.readBytes < static_cast<s32>(sizeof(header))) {
        std::printf("Dusklight PS3: PS3 save data is truncated; ignoring it\n");
        return;
    }
    std::memcpy(&header, image.data(), sizeof(header));
    if (header.magic != ImageMagic || header.version != ImageVersion || header.length > MaxFileBytes ||
        sizeof(header) + header.length > static_cast<u32>(transfer.readBytes))
    {
        std::printf("Dusklight PS3: PS3 save data has an unknown layout; ignoring it\n");
        return;
    }
    card.exists = header.exists != 0;
    card.stat = header.stat;
    card.data.assign(image.begin() + sizeof(header), image.begin() + sizeof(header) + header.length);
    std::printf("Dusklight PS3: loaded memory card from PS3 save data (%u bytes)\n", header.length);
}

bool storeToSaveData() {
    ImageHeader header{ImageMagic, ImageVersion, card.exists ? 1u : 0u,
                       static_cast<u32>(card.data.size()), card.stat};
    std::vector<u8> image(sizeof(header) + card.data.size());
    std::memcpy(image.data(), &header, sizeof(header));
    std::copy(card.data.begin(), card.data.end(), image.begin() + sizeof(header));
    Transfer transfer{&image, false, false, 0, 0};
    auto buffer = workBuffer();
    const int rc = cellSaveDataAutoSave2(CELL_SAVEDATA_VERSION_CURRENT, SaveDirectory,
                                         CELL_SAVEDATA_ERRDIALOG_ALWAYS, &buffer, onStat, onFile, 0,
                                         &transfer);
    if (rc != CELL_SAVEDATA_RET_OK) {
        std::printf("Dusklight PS3: saving to PS3 save data failed (0x%08x)\n", static_cast<unsigned>(rc));
        return false;
    }
    std::printf("Dusklight PS3: saved memory card to PS3 save data\n");
    card.dirty = false;
    return true;
}

bool validFile(const CARDFileInfo* info) {
    return info && info->chan == 0 && info->fileNo == 0 && card.exists;
}

bool matchesName(const char* name) {
    return name && std::strncmp(card.stat.fileName, name, CARD_FILENAME_MAX) == 0;
}
}  // namespace

extern "C" {
#if TARGET_PC
void CARDInit(const char*, const char*) {}
void CARDSetLoadType(CARDFileType) {}
#else
void CARDInit() {}
#endif

s32 CARDGetResultCode(s32 chan) { return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }

int CARDProbe(s32 chan) { return chan == 0; }

s32 CARDProbeEx(s32 chan, s32* memSize, s32* sectorSize) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    if (memSize) *memSize = 16;  // Mbit
    if (sectorSize) *sectorSize = SectorSize;
    return CARD_RESULT_READY;
}

s32 CARDMount(s32 chan, void*, CARDCallback) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (!card.loaded) {
        loadFromSaveData();
    }
    return CARD_RESULT_READY;
}

s32 CARDUnmount(s32 chan) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (card.dirty) {
        storeToSaveData();
    }
    return CARD_RESULT_READY;
}

s32 CARDCheck(s32 chan) { return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }

s32 CARDFormat(s32 chan) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    card.exists = false;
    card.stat = {};
    card.data.clear();
    card.dirty = true;
    return storeToSaveData() ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
}

s32 CARDFreeBlocks(s32 chan, s32* bytesNotUsed, s32* filesNotUsed) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    const s32 usedBlocks = card.exists ? static_cast<s32>((card.data.size() + SectorSize - 1) / SectorSize) : 0;
    if (bytesNotUsed) *bytesNotUsed = (CardBlocks - usedBlocks) * SectorSize;
    if (filesNotUsed) *filesNotUsed = CARD_MAX_FILE - (card.exists ? 1 : 0);
    return CARD_RESULT_READY;
}

s32 CARDGetSerialNo(s32 chan, u64* serialNo) {
    if (serialNo) *serialNo = 0x4455534B50533300ull;  // "DUSKPS3"
    return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD;
}

s32 CARDCreate(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    if (!fileName || size == 0 || size > MaxFileBytes || size % SectorSize != 0) {
        return CARD_RESULT_FATAL_ERROR;
    }
    std::lock_guard lock(cardMutex);
    if (card.exists) {
        return matchesName(fileName) ? CARD_RESULT_EXIST : CARD_RESULT_NOENT;
    }
    card.exists = true;
    card.stat = {};
    std::strncpy(card.stat.fileName, fileName, CARD_FILENAME_MAX);
    card.stat.length = size;
    std::memcpy(card.stat.gameName, "GZ2E", 4);
    std::memcpy(card.stat.company, "01", 2);
    card.stat.iconAddr = 0xffffffffu;
    card.stat.commentAddr = 0xffffffffu;
    card.data.assign(size, 0);
    card.dirty = true;
    if (fileInfo) {
        *fileInfo = {};
        fileInfo->chan = chan;
        fileInfo->fileNo = 0;
        fileInfo->length = static_cast<s32>(size);
    }
    return CARD_RESULT_READY;
}

s32 CARDFastOpen(s32 chan, s32 fileNo, CARDFileInfo* fileInfo) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (fileNo != 0 || !card.exists) {
        return CARD_RESULT_NOFILE;
    }
    if (fileInfo) {
        *fileInfo = {};
        fileInfo->chan = chan;
        fileInfo->fileNo = 0;
        fileInfo->length = static_cast<s32>(card.data.size());
    }
    return CARD_RESULT_READY;
}

s32 CARDOpen(s32 chan, const char* fileName, CARDFileInfo* fileInfo) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    {
        std::lock_guard lock(cardMutex);
        if (!card.exists || !matchesName(fileName)) {
            return CARD_RESULT_NOFILE;
        }
    }
    return CARDFastOpen(chan, 0, fileInfo);
}

s32 CARDClose(CARDFileInfo* fileInfo) {
    std::lock_guard lock(cardMutex);
    if (fileInfo) {
        fileInfo->chan = -1;
    }
    // The game closes the file after each complete save: commit it as one PS3 save.
    if (card.dirty) {
        storeToSaveData();
    }
    return CARD_RESULT_READY;
}

s32 CARDRead(const CARDFileInfo* fileInfo, void* buffer, s32 length, s32 offset) {
    std::lock_guard lock(cardMutex);
    if (!validFile(fileInfo)) {
        return CARD_RESULT_NOFILE;
    }
    if (!buffer || length < 0 || offset < 0 || static_cast<size_t>(offset) + length > card.data.size()) {
        return CARD_RESULT_LIMIT;
    }
    std::memcpy(buffer, card.data.data() + offset, length);
    return CARD_RESULT_READY;
}

s32 CARDWrite(const CARDFileInfo* fileInfo, const void* buffer, s32 length, s32 offset) {
    std::lock_guard lock(cardMutex);
    if (!validFile(fileInfo)) {
        return CARD_RESULT_NOFILE;
    }
    if (!buffer || length < 0 || offset < 0 || static_cast<size_t>(offset) + length > card.data.size()) {
        return CARD_RESULT_LIMIT;
    }
    std::memcpy(card.data.data() + offset, buffer, length);
    card.dirty = true;
    return CARD_RESULT_READY;
}

s32 CARDGetStatus(s32 chan, s32 fileNo, CARDStat* stat) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (fileNo != 0 || !card.exists) {
        return CARD_RESULT_NOFILE;
    }
    if (stat) {
        *stat = card.stat;
    }
    return CARD_RESULT_READY;
}

s32 CARDSetStatus(s32 chan, s32 fileNo, const CARDStat* stat) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (fileNo != 0 || !card.exists) {
        return CARD_RESULT_NOFILE;
    }
    if (stat) {
        // Name, size and ownership stay as created; the game updates banner, icons and comment.
        CARDStat updated = *stat;
        std::memcpy(updated.fileName, card.stat.fileName, CARD_FILENAME_MAX);
        updated.length = card.stat.length;
        std::memcpy(updated.gameName, card.stat.gameName, 4);
        std::memcpy(updated.company, card.stat.company, 2);
        card.stat = updated;
        card.dirty = true;
    }
    return CARD_RESULT_READY;
}

s32 CARDDelete(s32 chan, const char* fileName) {
    if (chan != 0) {
        return CARD_RESULT_NOCARD;
    }
    std::lock_guard lock(cardMutex);
    if (!card.exists || !matchesName(fileName)) {
        return CARD_RESULT_NOFILE;
    }
    card.exists = false;
    card.data.clear();
    card.stat = {};
    card.dirty = true;
    return storeToSaveData() ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
}
}
