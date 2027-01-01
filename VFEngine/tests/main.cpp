#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include "launch/ProcessCodePage.hpp"
#include "print/LogHost.hpp"
#include "threading/JobSystem.hpp"

// Tests.exe embeds the UTF-8 code page manifest like Editor.exe and Runtime.exe (VK-1684), so the
// suite runs with the same narrow-string encoding as the engine (test_unicode_paths checks it).
int main(int argc, char** argv)
{
    // A console shows the UTF-8 output (assertion values included) as UTF-8. Destroyed last.
    launch::Utf8ConsoleOutput utf8Console;

    // The lines of every DLL reach this log, as in the Editor and the Runtime (VK-1959).
    util::installLogHost();

    doctest::Context context;
    context.applyCommandLine(argc, argv);
    context.setOption("no-breaks", true);

    int result = context.run();

    // A test may leave the JobSystem running (Import starts it). Windows ends its workers before the static in
    // Threading.dll is destroyed, and that destructor then waits for them forever.
    threading::JobSystem::instance().shutdown();

    if (context.shouldExit())
        return result;

    return result;
}
