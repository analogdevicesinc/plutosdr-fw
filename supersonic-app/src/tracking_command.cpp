#include "tracking_command.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace gps {
using namespace std;
namespace {

constexpr uint32_t kMailboxDeviceId = 0x4754524B;
constexpr uint32_t kMailboxAbiVersion = 2;
constexpr uint64_t kMailboxBaseAddress = 0x43C10000;
constexpr size_t kMinimumMailboxBytes = 0x5C;
constexpr uint32_t kStatusCommandReady = 1U << 0;
constexpr uint32_t kStatusCommandPending = 1U << 1;
constexpr uint32_t kStatusResponseValid = 1U << 2;
constexpr uint32_t kStatusCounterValid = 1U << 3;
constexpr uint32_t kErrorMask = 0x7U;
constexpr uint32_t kResponseAllocated = 1;
constexpr uint32_t kResponseRejectedNoChannel = 2;
constexpr uint32_t kResponseRejectedInvalid = 3;

enum RegisterOffset : uint32_t {
  kDeviceId = 0x00,
  kAbiVersion = 0x04,
  kStatus = 0x08,
  kActivePrnMask = 0x0C,
  kCommandSequence = 0x10,
  kCommandPrn = 0x14,
  kDopplerQ16_16 = 0x18,
  kCodePhaseQ16_16 = 0x1C,
  kAcqSampleIndexLow = 0x20,
  kAcqSampleIndexHigh = 0x24,
  kStartSampleIndexLow = 0x28,
  kStartSampleIndexHigh = 0x2C,
  kPeakRatioQ16_16 = 0x30,
  kCommandCommit = 0x34,
  kResponseSequence = 0x38,
  kResponseStatus = 0x3C,
  kResponseAck = 0x40,
  kErrorStatus = 0x44,
  kErrorClear = 0x48,
  kCounterSnapshot = 0x4C,
  kRxCounterLow = 0x50,
  kRxCounterHigh = 0x54,
  kCounterAck = 0x58,
};

string trim(string value) {
  const size_t first = value.find_first_not_of(" \t\r\n");
  if (first == string::npos)
    return {};
  const size_t last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

bool readTextFile(const string &path, string &value) {
  ifstream input(path);
  if (!input || !getline(input, value))
    return false;
  value = trim(value);
  return true;
}

bool readHexFile(const string &path, uint64_t &value) {
  string text;
  if (!readTextFile(path, text))
    return false;
  char *end = nullptr;
  errno = 0;
  const unsigned long long parsed = strtoull(text.c_str(), &end, 0);
  if (errno != 0 || end == text.c_str() || *end != '\0')
    return false;
  value = static_cast<uint64_t>(parsed);
  return true;
}

struct UioLocation {
  string devicePath;
  size_t mappingSize;
};

bool validateUioEntry(const string &entryPath, const string &deviceName,
                      UioLocation &location) {
  string name;
  uint64_t address = 0;
  uint64_t size = 0;
  if (!readTextFile(entryPath + "/name", name) ||
      name != "gnss-tracking-mailbox")
    return false;
  if (!readHexFile(entryPath + "/maps/map0/addr", address) ||
      !readHexFile(entryPath + "/maps/map0/size", size))
    return false;
  if (address != kMailboxBaseAddress || size < kMinimumMailboxBytes ||
      size > numeric_limits<size_t>::max())
    return false;
  location.devicePath = "/dev/" + deviceName;
  location.mappingSize = static_cast<size_t>(size);
  return true;
}

bool locateUio(UioLocation &location, string &reason) {
  constexpr const char *kSysfsUio = "/sys/class/uio";
  const char *overridePath = getenv("GNSS_TRACKING_UIO");
  if (overridePath && *overridePath) {
    const string devicePath(overridePath);
    const size_t slash = devicePath.find_last_of('/');
    const string deviceName = devicePath.substr(slash == string::npos ? 0 : slash + 1);
    if (deviceName.size() < 4 || deviceName.compare(0, 3, "uio") != 0 ||
        !validateUioEntry(string(kSysfsUio) + "/" + deviceName, deviceName,
                          location)) {
      reason = "override is not the named tracking UIO device";
      return false;
    }
    location.devicePath = devicePath;
    return true;
  }

  DIR *directory = opendir(kSysfsUio);
  if (!directory) {
    reason = "UIO sysfs class is unavailable";
    return false;
  }
  bool found = false;
  dirent *entry = nullptr;
  while ((entry = readdir(directory)) != nullptr) {
    const string deviceName(entry->d_name);
    if (deviceName.size() < 4 || deviceName.compare(0, 3, "uio") != 0)
      continue;
    if (validateUioEntry(string(kSysfsUio) + "/" + deviceName, deviceName,
                         location)) {
      found = true;
      break;
    }
  }
  closedir(directory);
  if (!found)
    reason = "UIO device named gnss-tracking-mailbox was not found";
  return found;
}

class MappedUioRegisters final : public TrackingRegisterIo {
public:
  explicit MappedUioRegisters(const UioLocation &location) : size_(location.mappingSize) {
    fd_ = open(location.devicePath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0)
      return;
    void *mapping = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (mapping == MAP_FAILED)
      return;
    registers_ = static_cast<volatile uint32_t *>(mapping);
  }

  ~MappedUioRegisters() override {
    if (registers_)
      munmap(const_cast<uint32_t *>(registers_), size_);
    if (fd_ >= 0)
      close(fd_);
  }

  bool valid() const { return registers_ != nullptr; }
  size_t mappedBytes() const override { return size_; }

  uint32_t read32(uint32_t offset) override {
    atomic_thread_fence(memory_order_seq_cst);
    const uint32_t value = registers_[offset / sizeof(uint32_t)];
    atomic_thread_fence(memory_order_seq_cst);
    return value;
  }

  void write32(uint32_t offset, uint32_t value) override {
    atomic_thread_fence(memory_order_seq_cst);
    registers_[offset / sizeof(uint32_t)] = value;
    atomic_thread_fence(memory_order_seq_cst);
  }

private:
  int fd_ = -1;
  size_t size_ = 0;
  volatile uint32_t *registers_ = nullptr;
};

int32_t encodeSignedQ16_16(double value) {
  const double scaled = round(value * 65536.0);
  if (scaled >= numeric_limits<int32_t>::max())
    return numeric_limits<int32_t>::max();
  if (scaled <= numeric_limits<int32_t>::min())
    return numeric_limits<int32_t>::min();
  return static_cast<int32_t>(scaled);
}

uint32_t encodeUnsignedQ16_16(double value) {
  if (value <= 0.0)
    return 0;
  const double scaled = round(value * 65536.0);
  if (scaled >= numeric_limits<uint32_t>::max())
    return numeric_limits<uint32_t>::max();
  return static_cast<uint32_t>(scaled);
}

} // namespace

bool DisabledTrackingCommandSink::available() const { return false; }

TrackingSubmitResult DisabledTrackingCommandSink::service() {
  return TrackingSubmitResult::Unavailable;
}

TrackingSubmitResult DisabledTrackingCommandSink::submit(
    const AcquisitionResult &, optional<uint64_t>) {
  return TrackingSubmitResult::Unavailable;
}

TrackingMailboxSink::TrackingMailboxSink(unique_ptr<TrackingRegisterIo> registers,
                                         double sampleRateHz,
                                         double startGuardSeconds)
    : registers_(move(registers)),
      sampleRateHz_(sampleRateHz),
      startGuardSeconds_(startGuardSeconds) {
  if (!registers_ || registers_->mappedBytes() < kMinimumMailboxBytes ||
      !isfinite(sampleRateHz_) || sampleRateHz_ <= 0.0 ||
      !isfinite(startGuardSeconds_) || startGuardSeconds_ <= 0.0)
    return;
  valid_ = registers_->read32(kDeviceId) == kMailboxDeviceId &&
           registers_->read32(kAbiVersion) == kMailboxAbiVersion;
}

bool TrackingMailboxSink::available() const { return valid_; }

TrackingSubmitResult TrackingMailboxSink::service() { return serviceResponse(); }

TrackingSubmitResult TrackingMailboxSink::serviceResponse() {
  if (!valid_)
    return TrackingSubmitResult::Unavailable;
  const uint32_t errors = registers_->read32(kErrorStatus);
  if (errors & kErrorMask) {
    cerr << "Tracking mailbox error status 0x" << hex << errors << dec << '\n';
    registers_->write32(kErrorClear, errors & kErrorMask);
  }
  if (!pendingCommand_)
    return TrackingSubmitResult::NotDetected;

  const uint32_t status = registers_->read32(kStatus);
  if ((status & kStatusResponseValid) == 0)
    return TrackingSubmitResult::Pending;
  const uint32_t responseSequence = registers_->read32(kResponseSequence);
  if (responseSequence != pendingCommand_->sequence) {
    cerr << "Tracking mailbox response sequence mismatch: expected "
         << pendingCommand_->sequence << ", got " << responseSequence << '\n';
    return TrackingSubmitResult::ProtocolError;
  }

  const uint32_t response = registers_->read32(kResponseStatus);
  registers_->write32(kResponseAck, responseSequence);
  pendingPrnMask_ &= ~pendingCommand_->prnBit;
  pendingCommand_.reset();
  if (response == kResponseAllocated)
    return TrackingSubmitResult::Allocated;
  if (response == kResponseRejectedNoChannel ||
      response == kResponseRejectedInvalid)
    return TrackingSubmitResult::Rejected;
  return TrackingSubmitResult::ProtocolError;
}

bool TrackingMailboxSink::snapshotRxCounter(uint64_t &sampleIndex) {
  registers_->write32(kCounterSnapshot, 1);
  const auto deadline = chrono::steady_clock::now() + chrono::milliseconds(100);
  while ((registers_->read32(kStatus) & kStatusCounterValid) == 0 &&
         chrono::steady_clock::now() < deadline) {
    this_thread::sleep_for(chrono::milliseconds(1));
  }
  if ((registers_->read32(kStatus) & kStatusCounterValid) == 0)
    return false;
  const uint32_t low = registers_->read32(kRxCounterLow);
  const uint32_t high = registers_->read32(kRxCounterHigh);
  sampleIndex = (static_cast<uint64_t>(high) << 32) | low;
  registers_->write32(kCounterAck, 1);
  return true;
}

TrackingSubmitResult TrackingMailboxSink::submit(
    const AcquisitionResult &result,
    optional<uint64_t> acquisitionFirstSampleIndex) {
  if (!result.detected)
    return TrackingSubmitResult::NotDetected;
  if (!valid_)
    return TrackingSubmitResult::Unavailable;
  if (!acquisitionFirstSampleIndex)
    return TrackingSubmitResult::MissingSampleEpoch;

  const uint32_t prnBit = uint32_t{1} << (result.prn - 1);
  if (registers_->read32(kActivePrnMask) & prnBit)
    return TrackingSubmitResult::AlreadyActive;
  if (pendingPrnMask_ & prnBit)
    return TrackingSubmitResult::Pending;
  if (pendingCommand_)
    return TrackingSubmitResult::Busy;

  const uint32_t status = registers_->read32(kStatus);
  if ((status & kStatusCommandReady) == 0)
    return TrackingSubmitResult::Busy;

  uint64_t currentSampleIndex = 0;
  if (!snapshotRxCounter(currentSampleIndex))
    return TrackingSubmitResult::Busy;
  if (*acquisitionFirstSampleIndex > currentSampleIndex)
    return TrackingSubmitResult::MissingSampleEpoch;
  const double guardSamples = ceil(sampleRateHz_ * startGuardSeconds_);
  if (guardSamples > static_cast<double>(numeric_limits<uint64_t>::max() -
                                         currentSampleIndex))
    return TrackingSubmitResult::ProtocolError;
  const uint64_t startSampleIndex =
      currentSampleIndex + static_cast<uint64_t>(guardSamples);

  uint32_t sequence = nextSequence_++;
  if (sequence == 0)
    sequence = nextSequence_++;
  registers_->write32(kCommandSequence, sequence);
  registers_->write32(kCommandPrn, result.prn);
  registers_->write32(kDopplerQ16_16,
                      static_cast<uint32_t>(encodeSignedQ16_16(result.doppler_hz)));
  registers_->write32(kCodePhaseQ16_16,
                      encodeUnsignedQ16_16(result.code_phase_chips));
  registers_->write32(kAcqSampleIndexLow,
                      static_cast<uint32_t>(*acquisitionFirstSampleIndex));
  registers_->write32(kAcqSampleIndexHigh,
                      static_cast<uint32_t>(*acquisitionFirstSampleIndex >> 32));
  registers_->write32(kStartSampleIndexLow, static_cast<uint32_t>(startSampleIndex));
  registers_->write32(kStartSampleIndexHigh,
                      static_cast<uint32_t>(startSampleIndex >> 32));
  registers_->write32(kPeakRatioQ16_16,
                      encodeUnsignedQ16_16(result.peak_ratio));
  atomic_thread_fence(memory_order_seq_cst);
  registers_->write32(kCommandCommit, 1);
  pendingCommand_ = PendingCommand{sequence, prnBit};
  pendingPrnMask_ |= prnBit;
  return TrackingSubmitResult::Queued;
}

unique_ptr<TrackingCommandSink> createTrackingCommandSink(double sampleRateHz) {
  UioLocation location;
  string reason;
  if (!locateUio(location, reason)) {
    cerr << "Tracking unavailable: " << reason
         << "; acquisition will continue without RTL commands\n";
    return make_unique<DisabledTrackingCommandSink>();
  }

  auto registers = make_unique<MappedUioRegisters>(location);
  if (!registers->valid()) {
    cerr << "Tracking unavailable: could not map " << location.devicePath
         << "; acquisition will continue without RTL commands\n";
    return make_unique<DisabledTrackingCommandSink>();
  }
  auto mailbox = make_unique<TrackingMailboxSink>(move(registers), sampleRateHz);
  if (!mailbox->available()) {
    cerr << "Tracking unavailable: UIO mapping size, device ID, or ABI version "
            "is invalid; acquisition will continue without RTL commands\n";
    return make_unique<DisabledTrackingCommandSink>();
  }
  return mailbox;
}

} // namespace gps