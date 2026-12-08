#ifndef TRACKING_COMMAND_HPP
#define TRACKING_COMMAND_HPP

#include "gps_l1ca_acquisition.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace gps {
using namespace std;

enum class TrackingSubmitResult {
  NotDetected,
  Queued,
  Allocated,
  Pending,
  AlreadyActive,
  Busy,
  MissingSampleEpoch,
  Rejected,
  Unavailable,
  ProtocolError
};

class TrackingRegisterIo {
public:
  virtual ~TrackingRegisterIo() = default;
  virtual size_t mappedBytes() const = 0;
  virtual uint32_t read32(uint32_t offset) = 0;
  virtual void write32(uint32_t offset, uint32_t value) = 0;
};

class TrackingCommandSink {
public:
  virtual ~TrackingCommandSink() = default;
  virtual bool available() const = 0;
  virtual TrackingSubmitResult service() = 0;
  virtual TrackingSubmitResult submit(
      const AcquisitionResult &result,
      optional<uint64_t> acquisitionFirstSampleIndex) = 0;
};

class DisabledTrackingCommandSink final : public TrackingCommandSink {
public:
  bool available() const override;
  TrackingSubmitResult service() override;
  TrackingSubmitResult submit(
      const AcquisitionResult &result,
      optional<uint64_t> acquisitionFirstSampleIndex) override;
};

class TrackingMailboxSink final : public TrackingCommandSink {
public:
  TrackingMailboxSink(unique_ptr<TrackingRegisterIo> registers,
                      double sampleRateHz,
                      double startGuardSeconds = 0.1);

  bool available() const override;
  TrackingSubmitResult service() override;
  TrackingSubmitResult submit(
      const AcquisitionResult &result,
      optional<uint64_t> acquisitionFirstSampleIndex) override;

private:
  struct PendingCommand {
    uint32_t sequence;
    uint32_t prnBit;
  };

  TrackingSubmitResult serviceResponse();
  bool snapshotRxCounter(uint64_t &sampleIndex);

  unique_ptr<TrackingRegisterIo> registers_;
  double sampleRateHz_;
  double startGuardSeconds_;
  uint32_t nextSequence_ = 1;
  uint32_t pendingPrnMask_ = 0;
  optional<PendingCommand> pendingCommand_;
  bool valid_ = false;
};

// Discovers the named UIO endpoint; missing or incompatible hardware returns
// a disabled sink so acquisition remains usable without the tracker bitstream.
unique_ptr<TrackingCommandSink> createTrackingCommandSink(double sampleRateHz);

} // namespace gps

#endif