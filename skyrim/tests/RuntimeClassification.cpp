#include "PCH.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace
{
    REL::Module::Runtime ParseRuntime(const std::string& a_name)
    {
        if (a_name == "AE") {
            return REL::Module::Runtime::AE;
        }
        return a_name == "VR" ? REL::Module::Runtime::VR : REL::Module::Runtime::SE;
    }
}

// Arguments are <runtime> <version> <dll> triples. Each DLL is a resource-only image carrying that
// version, loaded the way the game's executable is, so this runs load_version(), the classifier the
// plugin really uses. The 1.7 line bumped the MINOR version, so the runtime split has to be a floor
// (minor >= 6 means AE), not a list of known builds: a dependency change that reverts to exact
// matching fails here instead of silently misclassifying the runtime as SE at load time.
int main(int argc, char** argv)
{
    if (argc < 4 || (argc - 1) % 3 != 0) {
        std::cerr << "usage: FasterLoadscreensRuntimeTests (<AE|SE|VR> <major.minor.patch> <dll>)...\n";
        return 1;
    }

    for (int i = 1; i + 2 < argc; i += 3) {
        const std::string runtimeName = argv[i];
        const std::string expectedVersion = std::string(argv[i + 1]) + ".0";
        const auto path = std::filesystem::absolute(argv[i + 2]);
        const std::string label = "Skyrim " + expectedVersion;

        if (!REL::Module::inject(path.wstring())) {
            std::cerr << label << ": REL::Module::inject failed for " << path << '\n';
            return 2;
        }
        const auto actualVersion = REL::Module::get().version().string(".");
        if (actualVersion != expectedVersion) {
            std::cerr << label << ": read version " << actualVersion << '\n';
            return 3;
        }
        if (REL::Module::GetRuntime() != ParseRuntime(runtimeName)) {
            std::cerr << label << ": classified as the wrong runtime, expected " << runtimeName << '\n';
            return 4;
        }
        const bool flagsMatch = REL::Module::IsAE() == (runtimeName == "AE") &&
            REL::Module::IsSE() == (runtimeName == "SE") && REL::Module::IsVR() == (runtimeName == "VR");
        if (!flagsMatch) {
            std::cerr << label << ": IsAE/IsSE/IsVR disagree with the runtime\n";
            return 5;
        }
        REL::Module::reset();
    }

    std::cout << "Runtime classification validated for " << (argc - 1) / 3 << " runtimes\n";
    return 0;
}
