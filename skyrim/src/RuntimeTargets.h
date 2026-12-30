#pragma once

#include <array>
#include <cstdint>

// Per-runtime engine addresses, shared by the plugin and the Address Library tests so the two can
// never drift apart. Every runtime except 1.7.99 was verified against its image in the Combined
// Ghidra project. No 1.7.99 image exists there, so its entries come from Address Library IDs and
// are additionally byte-checked at runtime, failing closed on a mismatch.
namespace FasterLoadscreens::RuntimeTargets
{
    struct LoopTargets
    {
        std::uint16_t major, minor, patch;
        std::uint32_t displayLoadingScreen;
        std::uint32_t stateCheck;
    };

    inline constexpr std::array kLoopTargets{
        LoopTargets{ 1, 5, 97, 0x63FA50, 0x5763B0 },    // SE 1.5.97
        LoopTargets{ 1, 6, 1170, 0x6D2120, 0x5FBFF0 },  // AE 1.6.1170 (Steam)
        LoopTargets{ 1, 6, 1179, 0x6D4350, 0x5FE350 },  // AE 1.6.1179 (GOG)
        LoopTargets{ 1, 7, 99, 0x6E49C0, 0x60E700 },    // AE 1.7.99
        LoopTargets{ 1, 7, 104, 0x6E4C20, 0x60E960 },   // AE 1.7.104
        LoopTargets{ 1, 4, 15, 0x648AE0, 0x57C980 },    // VR 1.4.15
    };

    struct CellTargets
    {
        std::uint16_t major, minor, patch;
        std::uint32_t queueCellLoad;      // ExteriorCellLoader::QueueCellLoad
        std::uint32_t tryCancel;          // ExteriorCellLoader::TryCancel
        std::uint32_t flushLoader;        // the flush the engine runs on its own loader when a teleport starts
        std::uint32_t loaderGlobal;       // the engine's ExteriorCellLoader*
        std::uint32_t addCellToBuffer;    // TES::AddCellToBuffer
        std::uint32_t unloadCell;         // TESDataHandler::UnloadCell
        std::uint32_t createPortalGraph;  // world setup: portal graph, multibound maps, scene nodes
        std::uint32_t unregisterCell;     // TESWorldSpace cell unregister (UnloadCell's last step)
        std::uint32_t getOrLoadCell;      // TESWorldSpace::GetOrLoadExteriorCell
        std::uint32_t sendObjectLoaded;   // BSTEventSource<TESObjectLoadedEvent>::SendEvent
        std::uint32_t sendCellLoaded;     // BSTEventSource<TESCellFullyLoadedEvent>::SendEvent
        std::uint32_t requestModel;       // the model precache behind Papyrus Game.RequestModel
        std::uint32_t freeModel;          // releases a precache handle (SE and VR take the cache and the entry)
        std::uint32_t entryDbGlobal;      // the resource cache global, SE and VR only
        std::uint32_t loadCellRecords;    // TESObjectCELL::LoadCellRecords
        std::uint32_t ioCompletions;      // IOManager::ProcessMainThreadCompletions
        std::uint32_t ioFrame;            // the Job_IO frame step that calls it
        std::uint32_t taskStateOffset;    // CellLoaderTask state field (VR's BSTask base is 8 bytes larger)
    };

    inline constexpr std::array kCellTargets{
        CellTargets{ 1, 5, 97, 0x24AD30, 0x24AFC0, 0x24B810, 0x2EC5CF8, 0x15C380, 0x16BDA0, 0x2B4610, 0x2B2380, 0x2B20E0, 0x165CA0, 0x165A00, 0xD2EE20, 0x1036A0, 0x1EBE448, 0x26A840, 0xD2CCE0, 0x5B3760, 0x38 },    // SE 1.5.97
        CellTargets{ 1, 6, 1170, 0x29C530, 0x29C7B0, 0x29C7A0, 0x30FDB38, 0x1A61D0, 0x1B66D0, 0x309050, 0x306CD0, 0x306A50, 0x1AFAF0, 0x1AF8A0, 0xE03AA0, 0x1957E0, 0, 0x2BF530, 0xE014E0, 0x646B10, 0x38 },  // AE 1.6.1170 (Steam)
        CellTargets{ 1, 6, 1179, 0x29C360, 0x29C5E0, 0x29C5D0, 0x30FEF38, 0x1A6000, 0x1B6500, 0x308E80, 0x306B00, 0x306880, 0x1AF920, 0x1AF6D0, 0xE054C0, 0x195610, 0, 0x2BF360, 0xE02F00, 0x648D70, 0x38 },  // AE 1.6.1179 (GOG)
        CellTargets{ 1, 7, 99, 0x2A1D90, 0x2A2030, 0x2A2020, 0x31A57B8, 0x1AB460, 0x1BBC80, 0x30F620, 0x30D360, 0x30D0E0, 0x1B50A0, 0x1B4E50, 0xFC8C20, 0x19ADC0, 0, 0x2C52D0, 0xFC6660, 0x659290, 0x38 },    // AE 1.7.99
        CellTargets{ 1, 7, 104, 0x2A1D90, 0x2A2030, 0x2A2020, 0x31A57B8, 0x1AB460, 0x1BBC80, 0x30F620, 0x30D360, 0x30D0E0, 0x1B50A0, 0x1B4E50, 0xFC8E80, 0x19ADC0, 0, 0x2C52D0, 0xFC68C0, 0x6594F0, 0x38 },   // AE 1.7.104
        CellTargets{ 1, 4, 15, 0x25C420, 0x25C6B0, 0x25C6A0, 0x2F8ABC8, 0x16CE40, 0x17C7C0, 0x2C5D80, 0x2C3AF0, 0x2C3850, 0x1763E0, 0x176140, 0xD771E0, 0x113C50, 0x1F82AF8, 0x27BE10, 0xD75080, 0x5BB370, 0x40 },    // VR 1.4.15
    };

    template <class Table>
    [[nodiscard]] constexpr const typename Table::value_type* Find(
        const Table& a_table, std::uint16_t a_major, std::uint16_t a_minor, std::uint16_t a_patch) noexcept
    {
        for (const auto& entry : a_table) {
            if (entry.major == a_major && entry.minor == a_minor && entry.patch == a_patch) {
                return &entry;
            }
        }
        return nullptr;
    }

    // Address Library stable IDs for the tables above, used by the mapping tests.
    struct StableIds
    {
        std::uint64_t displayLoadingScreen, stateCheck;
        std::uint64_t queueCellLoad, tryCancel, flushLoader, loaderGlobal;
        std::uint64_t addCellToBuffer, unloadCell, createPortalGraph, unregisterCell;
        std::uint64_t getOrLoadCell, sendObjectLoaded, sendCellLoaded;
        std::uint64_t requestModel, freeModel, entryDbGlobal, loadCellRecords;
        std::uint64_t ioCompletions, ioFrame;
    };

    // AE 1.6 and 1.7 share one ID space.
    inline constexpr StableIds kStableIdsAE{ 39039, 35405, 18541, 18543, 18542, 400899, 13434, 13721, 20514, 20461, 20460, 13665, 13664, 75780, 13154, 0, 19111, 75705, 36565 };
    inline constexpr StableIds kStableIdsSE{ 38085, 34550, 18150, 18152, 18162, 514741, 13280, 13623, 20071, 20027, 20026, 13573, 13572, 74038, 11275, 514145, 18637, 73969, 35566 };
}
