// One `valid run` at a time on Windows, no limit elsewhere (single_instance.hpp).
#include "valid/single_instance.hpp"

#include <cstdio>
#include <ctime>
#include <memory>
#include <string>

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
#ifdef _WIN32
    constexpr bool kLimited = true;
#else
    constexpr bool kLimited = false;
#endif
    // Its own name, so the test also passes while the service is running.
    const std::string name = "Global\\VALID-test-" + std::to_string(std::time(nullptr));
    auto first = std::make_unique<valid::SingleInstance>(name.c_str());
    expect(!first->taken(), "the first one starts");
    {
        valid::SingleInstance second(name.c_str());
        expect(second.taken() == kLimited, "a second one is refused on Windows only");
    }
    expect(valid::SingleInstance(name.c_str()).taken() == kLimited, "a refused one does not free the name");
    first.reset();
    expect(!valid::SingleInstance(name.c_str()).taken(), "free again once the first has ended");
    return failures ? 1 : 0;
}
