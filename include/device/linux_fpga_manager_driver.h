#pragma once

#include "fpga_device_driver.h"

#include <memory>
#include <string>
#include <vector>

struct FpgaFirmwareMapping {
    int resource_id{-1};
    int rp_id{-1};
    int function_id{-1};
    int bitstream_id{-1};
    std::string firmware_basename;
};

struct LinuxFpgaManagerPaths {
    std::string manager_root{"/sys/class/fpga_manager/fpga0"};
    std::string firmware_root{"/lib/firmware"};
    int device_cpu_core{-1};
    bool prepare_flags_once{false};
    bool experimental_npu_dpr{false};
    bool acknowledge_unverified_dpr{false};
};

enum class LinuxFpgaManagerErrorCode {
    NONE = 0,
    FIRMWARE_NOT_FOUND = 1200,
    FLAGS_WRITE_FAILED = 1201,
    FIRMWARE_WRITE_FAILED = 1202,
    STATE_READ_FAILED = 1203,
    STATE_NOT_OPERATING = 1204,
    IO_EXCEPTION = 1205,
    FLAGS_STATE_CHANGED = 1206,
    PREPARATION_RESOURCE_BUSY = 1207,
    SESSION_QUARANTINED = 1208
};

class LinuxFpgaManagerDriver final : public IFpgaDeviceDriver {
public:
    explicit LinuxFpgaManagerDriver(
        std::vector<FpgaFirmwareMapping> firmware_mappings,
        LinuxFpgaManagerPaths paths = {});
    ~LinuxFpgaManagerDriver() override;

    LinuxFpgaManagerDriver(const LinuxFpgaManagerDriver&) = delete;
    LinuxFpgaManagerDriver& operator=(const LinuxFpgaManagerDriver&) = delete;

    bool initialize() override;
    bool configure_async(ReconfigurationRequest request,
                         CompletionCallback callback) override;
    bool execute_async(ExecutionRequest request,
                       CompletionCallback callback) override;
    bool reset_rp(int resource_id, int rp_id) override;
    void shutdown() override;
    bool is_callback_thread() const override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
