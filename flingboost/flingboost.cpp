/*
 * Copyright (C) 2026 The PixelOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "FlingBoost"

#include <android-base/logging.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_process.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace {

constexpr const char* kServiceName = "flingboost";
constexpr const char* kDescriptor = "android.widget.IFlingBoost";
constexpr const char* kPowerServiceName = "android.hardware.power.IPower/default";

constexpr transaction_code_t kTransactionFlingStart = FIRST_CALL_TRANSACTION;
constexpr transaction_code_t kTransactionFlingEnd = FIRST_CALL_TRANSACTION + 1;

constexpr int32_t kMinDurationMs = 50;
constexpr int32_t kMaxDurationMs = 3000;
constexpr uid_t kFirstAppUid = 10000;
constexpr auto kMinStartInterval = std::chrono::milliseconds(80);
constexpr auto kBudgetWindow = std::chrono::seconds(15);
constexpr int32_t kMaxAppBudgetMs = 12000;
constexpr size_t kMaxTrackedUids = 64;

struct UidRateState {
    std::chrono::steady_clock::time_point lastStart{};
    std::chrono::steady_clock::time_point windowStart{};
    int32_t usedBudgetMs = 0;
    int32_t activeChargedMs = 0;
};

AIBinder_Class* gFlingClass = nullptr;
std::mutex gPowerExtMutex;
AIBinder* gPowerExt = nullptr;
std::mutex gRateMutex;
uid_t gActiveUid = 0;
bool gHasActiveBoost = false;
std::unordered_map<uid_t, UidRateState> gUidRates;

AIBinder* getPowerExtLocked() {
    if (gPowerExt != nullptr) {
        if (AIBinder_isAlive(gPowerExt)) {
            return gPowerExt;
        }
        AIBinder_decStrong(gPowerExt);
        gPowerExt = nullptr;
    }

    AIBinder* powerBinder = AServiceManager_checkService(kPowerServiceName);
    if (powerBinder == nullptr) {
        return nullptr;
    }

    AIBinder* extBinder = nullptr;
    binder_status_t status = AIBinder_getExtension(powerBinder, &extBinder);
    AIBinder_decStrong(powerBinder);

    if (status != STATUS_OK || extBinder == nullptr) {
        if (extBinder != nullptr) {
            AIBinder_decStrong(extBinder);
        }
        return nullptr;
    }

    if (!AIBinder_associateClass(extBinder, gFlingClass)) {
        LOG(ERROR) << "Power HAL extension descriptor mismatch";
        AIBinder_decStrong(extBinder);
        return nullptr;
    }

    gPowerExt = extBinder;
    return gPowerExt;
}

void forwardToPowerHal(transaction_code_t code, int32_t durationMs, int32_t type) {
    std::lock_guard<std::mutex> lock(gPowerExtMutex);
    AIBinder* ext = getPowerExtLocked();
    if (ext == nullptr) {
        return;
    }

    AParcel* in = nullptr;
    binder_status_t status = AIBinder_prepareTransaction(ext, &in);
    if (status != STATUS_OK || in == nullptr) {
        if (in != nullptr) AParcel_delete(in);
        return;
    }

    if (AParcel_writeInt32(in, durationMs) != STATUS_OK ||
        AParcel_writeInt32(in, type) != STATUS_OK) {
        AParcel_delete(in);
        return;
    }

    AParcel* out = nullptr;
    status = AIBinder_transact(ext, code, &in, &out, FLAG_ONEWAY);
    if (out != nullptr) {
        AParcel_delete(out);
    }
    if (status != STATUS_OK) {
        AIBinder_decStrong(gPowerExt);
        gPowerExt = nullptr;
    }
}

void* onCreate(void* args) {
    return args;
}

void onDestroy(void* /*userData*/) {}

void reconcileActiveBoostLocked(UidRateState& state, std::chrono::steady_clock::time_point now) {
    if (state.activeChargedMs <= 0) {
        return;
    }
    int64_t elapsedMs = 0;
    if (state.lastStart != std::chrono::steady_clock::time_point{} && now > state.lastStart) {
        elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.lastStart).count();
    }
    const int32_t actualMs = static_cast<int32_t>(
            std::clamp<int64_t>(elapsedMs, 0, state.activeChargedMs));
    const int32_t refundMs = state.activeChargedMs - actualMs;
    state.usedBudgetMs = std::max(0, state.usedBudgetMs - refundMs);
    state.activeChargedMs = 0;
}

bool allowFlingStart(uid_t uid, int32_t durationMs) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(gRateMutex);

    if (uid >= kFirstAppUid) {
        if (gUidRates.size() >= kMaxTrackedUids && gUidRates.find(uid) == gUidRates.end()) {
            for (auto it = gUidRates.begin(); it != gUidRates.end();) {
                if ((now - it->second.lastStart) > kBudgetWindow) {
                    it = gUidRates.erase(it);
                } else {
                    ++it;
                }
            }
            if (gUidRates.size() >= kMaxTrackedUids) {
                gUidRates.clear();
            }
        }

        UidRateState& state = gUidRates[uid];
        if (state.lastStart != std::chrono::steady_clock::time_point{} &&
            (now - state.lastStart) < kMinStartInterval) {
            return false;
        }
        reconcileActiveBoostLocked(state, now);
        if (state.windowStart == std::chrono::steady_clock::time_point{} ||
            (now - state.windowStart) >= kBudgetWindow) {
            state.windowStart = now;
            state.usedBudgetMs = 0;
        }
        if (state.usedBudgetMs + durationMs > kMaxAppBudgetMs) {
            return false;
        }
        state.lastStart = now;
        state.usedBudgetMs += durationMs;
        state.activeChargedMs = durationMs;
    }

    gActiveUid = uid;
    gHasActiveBoost = true;
    return true;
}

bool allowFlingEnd(uid_t uid) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(gRateMutex);
    if (!gHasActiveBoost) {
        return false;
    }
    if (uid >= kFirstAppUid && uid != gActiveUid) {
        return false;
    }
    if (gActiveUid >= kFirstAppUid) {
        auto it = gUidRates.find(gActiveUid);
        if (it != gUidRates.end()) {
            reconcileActiveBoostLocked(it->second, now);
        }
    }
    gHasActiveBoost = false;
    return true;
}

binder_status_t onTransact(AIBinder* /*binder*/, transaction_code_t code, const AParcel* in,
                           AParcel* /*out*/) {
    const uid_t callingUid = AIBinder_getCallingUid();
    int32_t durationMs = 0;
    int32_t type = 0;

    if (code == kTransactionFlingStart) {
        if (AParcel_readInt32(in, &durationMs) != STATUS_OK ||
            AParcel_readInt32(in, &type) != STATUS_OK) {
            return STATUS_BAD_VALUE;
        }
        if (durationMs <= 0) {
            return STATUS_OK;
        }
        durationMs = std::clamp(durationMs, kMinDurationMs, kMaxDurationMs);
        type = (type == 2) ? 2 : 1;
        if (!allowFlingStart(callingUid, durationMs)) {
            return STATUS_OK;
        }
        forwardToPowerHal(kTransactionFlingStart, durationMs, type);
        return STATUS_OK;
    }

    if (code == kTransactionFlingEnd) {
        if (!allowFlingEnd(callingUid)) {
            return STATUS_OK;
        }
        forwardToPowerHal(kTransactionFlingEnd, 0, 0);
        return STATUS_OK;
    }

    return STATUS_UNKNOWN_TRANSACTION;
}

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);

    gFlingClass = AIBinder_Class_define(kDescriptor, onCreate, onDestroy, onTransact);
    if (gFlingClass == nullptr) {
        LOG(FATAL) << "Failed to define IFlingBoost binder class";
    }

    AIBinder* binder = AIBinder_new(gFlingClass, nullptr);
    if (binder == nullptr) {
        LOG(FATAL) << "Failed to allocate IFlingBoost binder";
    }

    binder_status_t status = AServiceManager_addService(binder, kServiceName);
    if (status != STATUS_OK) {
        LOG(FATAL) << "Failed to register " << kServiceName << " service: " << status;
    }

    LOG(INFO) << "Registered " << kServiceName << " service";
    ABinderProcess_joinThreadPool();

    AIBinder_decStrong(binder);
    return 1;
}
