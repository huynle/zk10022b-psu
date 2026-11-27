// A scripted stand-in for the esp-fleet-ota state machine (IOtaEngine). It mimics the library's observable behaviour:
// update() asks the device hooks first (canUpdateNow, then onBeforeUpdate), pending_verify polls selfTest() from loop(),
// a refusal is recorded as last_result "refused". Used only by test_ota; test_ota_integration runs the REAL library.
#pragma once
#include <functional>
#include <string>
#include <vector>
#include "config.h"
#include "fota_io.h"
#include "fota_result.h"
#include "ota_logic.h"

struct FakeOtaEngine : IOtaEngine {
    fota::IDeviceHooks* hooks = nullptr;
    std::function<void(const char*)> onCall;
    std::vector<std::string> calls;
    std::string availableVersion = "0.4.1";   // what check() finds
    std::string shown;                         // what status() reports as available
    std::string slot = "app0";
    fota::Reason checkResult = fota::Reason::none;
    fota::Reason updateResult = fota::Reason::none;
    fota::Reason lastCheck = fota::Reason::none;
    fota::State state = fota::State::idle;
    fota::LastResult last;
    uint32_t progress = 0, total = 0;
    bool rolledBack = false;
    std::string lastUpdateVersion;

    int count(const char* s) const { int n = 0; for (auto& c : calls) n += c == s; return n; }
    void record(const char* s) { calls.push_back(s); if (onCall) onCall(s); }
    static bool busyState(fota::State s) {
        return s == fota::State::downloading || s == fota::State::verifying || s == fota::State::rebooting || s == fota::State::pending_verify;
    }

    void begin() override { calls.push_back("begin"); }
    void loop() override {
        if (state != fota::State::pending_verify || !hooks) return;
        fota::SelfTest r = hooks->selfTest();
        if (r == fota::SelfTest::pending) return;
        if (r == fota::SelfTest::pass) { state = fota::State::ok; last.kind = fota::ResultKind::ok; last.reason = fota::Reason::none; return; }
        rolledBack = true;
        last.kind = fota::ResultKind::rolled_back; last.reason = fota::Reason::self_test_failed;
        state = fota::State::failed;
    }
    fota::Reason check() override {
        record("check");
        lastCheck = checkResult;
        if (checkResult != fota::Reason::none) { shown.clear(); return checkResult; }
        shown = availableVersion;
        state = fota::State::available;
        return fota::Reason::none;
    }
    fota::Reason update(const char* version) override {
        record("update");
        lastUpdateVersion = version ? version : "";
        if (busyState(state)) return fota::Reason::busy;
        auto refuse = [&](fota::Reason r) { last.kind = fota::ResultKind::refused; last.reason = r; return r; };
        if (updateResult != fota::Reason::none) return refuse(updateResult);
        if (lastUpdateVersion != availableVersion) return refuse(fota::Reason::version_mismatch);
        char why[64];
        if (hooks && !hooks->canUpdateNow(why, sizeof why)) return refuse(fota::Reason::device_refused);
        if (hooks) hooks->onBeforeUpdate();
        state = fota::State::downloading;
        return fota::Reason::none;
    }
    fota::OtaStatus status() const override {
        return fota::OtaStatus{PSU_FW_VERSION, slot.c_str(), state, last, shown.c_str(), lastCheck, progress, total, false, 0};
    }
    fota::State currentState() const override { return state; }
};
