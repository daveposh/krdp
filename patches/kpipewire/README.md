# KPipeWire optimization patch

This patch preserves the companion KPipeWire changes used with this KRdp branch.
It improves encoder thread scheduling, frame pacing, and the VAAPI speed preset.
It must be applied to KPipeWire, which is a separate dependency.

Base KPipeWire commit: `fc3434f7e02db388d30b6df24880c621fc1d7082`.
Original optimization commit: `32bcd6b89ca762cdee5035a6635b4d0861ebc73f`.

From a KPipeWire checkout at the base commit, run:

```sh
git am /path/to/krdp/patches/kpipewire/0001-low-latency-encoding.patch
```

Build and install the patched KPipeWire using its normal CMake workflow before
building KRdp against it. The patch is included for reproducibility; the KRdp
build does not apply it automatically.
