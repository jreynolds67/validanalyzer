// One `valid run` at a time on a Windows PC (Jack, Dec 22): the appliance
// has the resources for one, and a second one makes both drop frames.
// Elsewhere (a bench Mac running several side by side) there is no limit.
#pragma once

namespace valid {

// Held for as long as the service runs. The system releases it when the
// process ends, however it ends, so nothing is left behind by a crash.
class SingleInstance {
public:
    static constexpr const char* kRunName = "Global\\VALID-Lip-Sync-Analyzer-run";

    explicit SingleInstance(const char* name = kRunName);
    ~SingleInstance();
    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;

    // Another process (any folder, any user, any session) holds the name.
    bool taken() const { return taken_; }

private:
    void* handle_ = nullptr;
    bool taken_ = false;
};

}  // namespace valid
