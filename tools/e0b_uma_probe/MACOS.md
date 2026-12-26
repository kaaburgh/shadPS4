# macOS probe (experimental)

The macOS path uses a `shm_open` shared backing. `e0b_guest_memory_check` checks CPU aliasing, unmapping and remapping; it requires no GPU. The GitHub Actions job builds and runs this check on arm64, and compiles the probe objects for x86_64 without linking because Homebrew's arm64 Vulkan loader is not necessarily universal. The job does not currently install a Vulkan ICD or test GPU imports. A failed Vulkan enumeration is reported as unavailable and does not prove a specific cause.

Neither Linux runs with `__APPLE__` defined nor the GitHub-hosted VM prove behavior on Apple Silicon hardware. GPU import, synchronization, BDA, sparse buffers and x86_64 execution under Rosetta require further tests. This branch is experimental and not ready to merge.
