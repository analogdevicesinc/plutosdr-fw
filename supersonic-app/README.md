# Supersonic GNSS App

## Build / Run

Native Linux:

```sh
sudo apt install build-essential pkg-config libiio-dev
make native
make test                         # Native acquisition tests; no Pluto required
./build/native/gnss_receiver      # Continuous capture/acquisition; Ctrl+C to stop
make clean
```

Zynq cross-build (uses the Buildroot toolchain and sysroot from `plutosdr-fw`):

```sh
make zynq
```

Output: `build/zynq/gnss_receiver`.

Upload `build/zynq/gnss_receiver` to the Zynq processor and run; Ctrl+C stops it. Set `GNSS_TRACKING_UIO=/dev/uioX` if the mailbox is not `/dev/uio0`.

## Verified Linux / Pluto Path

- RX IIO device `cf-ad9361-lpc`: voltage0 = I, voltage1 = Q; signed 12-bit samples in 16-bit storage, interpreted as `I + jQ`.
- Effective rate is read from `cf-ad9361-lpc/voltage0/sampling_frequency`. The checked-in `cf_axi_adc_core` driver derives it from the parent ADC clock and active decimation factor; the app rejects rates that do not yield an integer samples-per-millisecond count.
- In `hdl/projects/pluto/system_bd.tcl`, `axi_ad9361/adc_data_i0/q0` feed `rx_fir_decimator`. Its `data_out_0/1` feed CPACK channels 0/1; `valid_out_0` drives CPACK write enable. CPACK's packed output feeds `axi_ad9361_adc_dma`, which writes DDR through PS HP1.
- Tracker tap: use the same post-decimation I/Q samples and valid event feeding CPACK/DMA, on `axi_ad9361/l_clk`. Preserve channel order and sign extension. Count only valid complex sample events. Report downstream DMA/CPACK overflow as a discontinuity; do not claim a continuous epoch across a dropped sample.
- `0x43C10000` is free in the inspected packaged XSA. The existing DTS `mwipcore@43c00000` entry is not present in the XSA. This app does not modify the Pluto RTL or device tree.
- Capture is continuous in non-overlapping 2 ms windows. Acquisition runs synchronously and may not keep up with the live stream. Refill errors/partial scans stop capture; silent DMA loss is not detectable in current userspace.

## Sample-Time Contract

- Acquisition convention: `x[n] = code[(n-k) mod 1023]` reports positive code delay `k`. `CODE_PHASE_Q16_16` is this delay, in chips, at the first sample of the acquisition window.
- Tracker input requires a 64-bit monotonic RX sample counter in the RX sample-clock domain, incremented on the valid complex event at the shared CPACK/DMA tap. The mailbox snapshot counter must use the same point.
- Current Pluto IIO buffers contain I/Q only. No verified hardware counter or timestamp identifies the first sample in an IIO window; `main.cpp`'s sample count is process-local and is not sent as a hardware epoch. The app prints acquisition results but defers mailbox submission with `MissingSampleEpoch` until aligned metadata exists.
- Required Linux/RTL work: attach the hardware counter for the first sample of each DMA/IIO buffer (descriptor metadata or equivalent driver/IIO scan metadata), then preserve the first window sample's counter across refills. Do not infer this from refill time or userspace sample counts.
- Linux snapshots the current hardware counter and requests `START_SAMPLE_INDEX` 100 ms ahead. From acquisition epoch to tracker start, code-delay phase advances as `(acq_delay_chips - delta_samples * 1.023e6 / Fs) mod 1023`. The tracker should schedule the channel at that counter value and apply the phase advance; its local code-generator phase is the corresponding negative delay modulo 1023.

## Acquisition Mailbox ABI v2 (Proposed RTL)

The app discovers UIO by sysfs name `gnss-tracking-mailbox`; `GNSS_TRACKING_UIO=/dev/uioX` is an optional path override. It validates `maps/map0/addr == 0x43C10000`, map size >= `0x5C`, device ID, and ABI version. Missing UIO or invalid identity selects a no-op sink; acquisition continues and prints detected PRNs.

The target kernel currently has `CONFIG_UIO=y` and `CONFIG_UIO_PDRV_GENIRQ=y`. The checked-in driver requires the OF match parameter `uio_pdrv_genirq.of_id=generic-uio` (kernel command line when built-in; module option if modular). Device-tree node:

```dts
&fpga_axi {
	gnss_tracker: tracking-mailbox@43c10000 {
		compatible = "generic-uio";
		linux,uio-name = "gnss-tracking-mailbox";
		reg = <0x43c10000 0x1000>;
		status = "okay";
	};
};
```

32-bit words; reset defaults are zero except ID/version and `STATUS.COMMAND_READY=1`:

| Offset | Register | Access / semantics |
| --- | --- | --- |
| `0x00` | `DEVICE_ID` | RO, `0x4754524B` (`GTRK`) |
| `0x04` | `ABI_VERSION` | RO, `2` |
| `0x08` | `STATUS` | RO: bit0 ready, bit1 command pending, bit2 response valid, bit3 counter snapshot valid |
| `0x0C` | `ACTIVE_PRN_MASK` | RO; set only when a channel is allocated; clear on release |
| `0x10` | `COMMAND_SEQUENCE` | RW; nonzero sequence from Linux |
| `0x14` | `COMMAND_PRN` | RW, unsigned 1-32 |
| `0x18` | `DOPPLER_Q16_16` | RW, signed residual Hz, Q16.16 |
| `0x1C` | `CODE_PHASE_Q16_16` | RW, code delay chips, unsigned Q16.16 modulo 1023 |
| `0x20`, `0x24` | `ACQ_SAMPLE_INDEX_LO/HI` | RW, hardware index of acquisition-window first sample |
| `0x28`, `0x2C` | `START_SAMPLE_INDEX_LO/HI` | RW, future hardware sample index to start tracking |
| `0x30` | `PEAK_RATIO_Q16_16` | RW, unsigned Q16.16 |
| `0x34` | `COMMAND_COMMIT` | WO; write 1 to atomically snapshot/enqueue the full command |
| `0x38` | `RESPONSE_SEQUENCE` | RO; sequence being acknowledged |
| `0x3C` | `RESPONSE_STATUS` | RO: 0 none, 1 allocated, 2 rejected/no channel, 3 rejected/invalid |
| `0x40` | `RESPONSE_ACK` | WO; write matching response sequence to clear response-valid |
| `0x44` | `ERROR_STATUS` | RO sticky: bit0 commit while busy, bit1 command FIFO overflow, bit2 tracking-result overflow |
| `0x48` | `ERROR_CLEAR` | WO, W1C for error bits |
| `0x4C` | `COUNTER_SNAPSHOT` | WO; write 1 to latch RX-domain sample counter |
| `0x50`, `0x54` | `RX_COUNTER_LO/HI` | RO, latched 64-bit counter |
| `0x58` | `COUNTER_ACK` | WO; write 1 to clear counter-valid |

`COMMAND_READY` means the one-command slot and response slot are free. Linux writes sequence/payload, applies an I/O barrier, then commits. RTL snapshots atomically into an async FIFO crossing to the RX clock. `COMMAND_PENDING` covers dispatch/allocation; only then does the response report allocated/rejected. `ACTIVE_PRN_MASK` is allocation state, not queue state. Commit while not ready must set sticky overflow/error and never overwrite a command. No IRQ is required; Linux services responses between acquisition windows.

## Tracking Results to Linux (Proposed)

Per 1 ms channel epoch: PRN/channel, sample index, tracking/lock flags, prompt/early/late complex correlators, optional C/N0. Example record: six signed 16-bit I/Q values (12 B), 64-bit epoch (8 B), C/N0 (2 B), IDs/flags/padding (10 B) = 32 B. At 1 kHz: about 32 kB/s/channel, 384 kB/s for 12 channels, 1.0 MB/s for 32. Use an async FIFO for CDC plus a DMA-backed DDR ring and Linux notification for sustained multi-channel results; AXI-Lite is only for commands/status. This return path is not implemented.
