#include "PCH.h"
#include "RuntimeTargets.h"

#include <array>
#include <charconv>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
    bool ParseVersion(std::string_view a_text, std::uint16_t (&a_out)[3])
    {
        const char* cursor = a_text.data();
        const char* const end = cursor + a_text.size();
        for (int i = 0; i < 3; ++i) {
            const auto [ptr, ec] = std::from_chars(cursor, end, a_out[i]);
            if (ec != std::errc{} || (i < 2 && (ptr == end || *ptr != '.')) || (i == 2 && ptr != end)) {
                return false;
            }
            cursor = ptr + 1;
        }
        return true;
    }
}

// Checks the RVA tables the plugin ships against a real Address Library database, so an edit to a
// table or a wrong ID fails here. VR is not covered: its database is a CSV keyed by SE IDs, not on
// the test fixtures; VR's table entries were read from its image in the Combined Ghidra project.
int main(int argc, char** argv)
{
    if (argc != 3) {
        std::cerr << "usage: FasterLoadscreensAddressLibraryTests <major.minor.patch> <database>\n";
        return 1;
    }

    std::uint16_t parts[3]{};
    if (!ParseVersion(argv[1], parts)) {
        std::cerr << "bad version: " << argv[1] << '\n';
        return 2;
    }
    const auto* loop = FasterLoadscreens::RuntimeTargets::Find(FasterLoadscreens::RuntimeTargets::kLoopTargets, parts[0], parts[1], parts[2]);
    const auto* cell = FasterLoadscreens::RuntimeTargets::Find(FasterLoadscreens::RuntimeTargets::kCellTargets, parts[0], parts[1], parts[2]);
    if (!loop || !cell) {
        std::cerr << "no table entry for Skyrim " << argv[1] << '\n';
        return 2;
    }

    const REL::Version runtime{ parts[0], parts[1], parts[2], 0 };
    const bool isAE = parts[1] >= 6;
    if (!REL::Module::mock(runtime, isAE ? REL::Module::Runtime::AE : REL::Module::Runtime::SE)) {
        std::cerr << "REL::Module::mock failed for Skyrim " << runtime.string(".") << '\n';
        return 3;
    }

    const auto path = std::filesystem::absolute(argv[2]);
    if (!REL::IDDB::inject(path.wstring(), runtime)) {
        std::cerr << "CommonLib failed to load the database: " << path << '\n';
        return 4;
    }

    const auto& ids = isAE ? FasterLoadscreens::RuntimeTargets::kStableIdsAE : FasterLoadscreens::RuntimeTargets::kStableIdsSE;
    struct Mapping
    {
        std::uint64_t id;
        std::uint32_t expected;
        const char* name;
    };
    std::vector<Mapping> mappings{
        Mapping{ ids.displayLoadingScreen, loop->displayLoadingScreen, "DisplayLoadingScreen" },
        Mapping{ ids.stateCheck, loop->stateCheck, "ServingThread::stateCheck" },
        Mapping{ ids.queueCellLoad, cell->queueCellLoad, "ExteriorCellLoader::QueueCellLoad" },
        Mapping{ ids.tryCancel, cell->tryCancel, "ExteriorCellLoader::TryCancel" },
        Mapping{ ids.flushLoader, cell->flushLoader, "ExteriorCellLoader flush" },
        Mapping{ ids.loaderGlobal, cell->loaderGlobal, "ExteriorCellLoader global" },
        Mapping{ ids.addCellToBuffer, cell->addCellToBuffer, "TES::AddCellToBuffer" },
        Mapping{ ids.unloadCell, cell->unloadCell, "TESDataHandler::UnloadCell" },
        Mapping{ ids.createPortalGraph, cell->createPortalGraph, "world setup" },
        Mapping{ ids.unregisterCell, cell->unregisterCell, "worldspace cell unregister" },
        Mapping{ ids.getOrLoadCell, cell->getOrLoadCell, "TESWorldSpace::GetOrLoadExteriorCell" },
        Mapping{ ids.sendObjectLoaded, cell->sendObjectLoaded, "SendEvent TESObjectLoadedEvent" },
        Mapping{ ids.sendCellLoaded, cell->sendCellLoaded, "SendEvent TESCellFullyLoadedEvent" },
        Mapping{ ids.requestModel, cell->requestModel, "model precache" },
        Mapping{ ids.freeModel, cell->freeModel, "model precache release" },
        Mapping{ ids.loadCellRecords, cell->loadCellRecords, "TESObjectCELL::LoadCellRecords" },
        Mapping{ ids.ioCompletions, cell->ioCompletions, "IOManager completions" },
        Mapping{ ids.ioFrame, cell->ioFrame, "Job_IO frame step" },
    };

    if (ids.entryDbGlobal != 0) {
        mappings.push_back(Mapping{ ids.entryDbGlobal, cell->entryDbGlobal, "resource cache global" });
    }

    int result = 0;
    for (const auto& mapping : mappings) {
        const auto actual = REL::ID(mapping.id).offset();
        if (actual != mapping.expected) {
            std::cerr << mapping.name << " (ID " << mapping.id << "): table says 0x" << std::hex << mapping.expected
                      << ", database says 0x" << actual << std::dec << '\n';
            result = 5;
        }
    }

    REL::IDDB::reset();
    REL::Module::reset();
    if (result == 0) {
        std::cout << "Skyrim " << runtime.string(".") << " tables match the Address Library\n";
    }
    return result;
}
