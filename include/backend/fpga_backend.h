#pragma once

#include "backend/backend.h"
#include "fpga_device_driver.h"
#include "rp_state_manager.h"

#include <functional>
#include <memory>
#include <optional>
#include <vector>

class ExecutionRegistry;

enum class FpgaBackendResourceMode {
    DYNAMIC_RECONFIGURABLE,
    STATIC_FUNCTION,
    RESIDENT_RP
};

class FpgaBackend final : public ExecutionBackend {
public:
    using ReconfigurationCallback =
        std::function<void(ReconfigurationResult)>;
    using EventCallback = std::function<void(FpgaEvent)>;

    FpgaBackend(std::shared_ptr<IFpgaDeviceDriver> driver,
                std::vector<RpCompatibilityEntry> compatibility,
                EventCallback event_callback = {},
                FpgaBackendResourceMode resource_mode =
                    FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,
                std::shared_ptr<const ExecutionRegistry> registry = {});
    ~FpgaBackend() override;

    FpgaBackend(const FpgaBackend&) = delete;
    FpgaBackend& operator=(const FpgaBackend&) = delete;

    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request,
                        CompletionCallback on_complete) override;
    void shutdown() override;
    bool cancel(uint64_t request_id);
    std::string backend_name() const override { return "FpgaBackend"; }
    bool is_preemptable() const override { return false; }
    bool supports_npu_compute_window(const ExecutionTarget& target) const override;
    RpHandoffRole rp_handoff_role(const ExecutionTarget& target) const override;

    ReconfigurationSubmitStatus configure(
        ReconfigurationRequest request,
        ReconfigurationCallback on_complete);
    std::optional<RpStateSnapshot> get_rp_state(int resource_id,
                                               int rp_id) const;
    bool recover_rp(int resource_id, int rp_id);
    bool verify_residency_async(ReconfigurationRequest request, IFpgaDeviceDriver::CompletionCallback callback);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
