#!/usr/bin/env bash
set -euo pipefail

REPO="nk25719/FunctionGeneratorESP32"
RUN_ID="46059138102"
VERSION="0.0.10"
RC="1"
EXPECTED_COMMIT="2dd7d3fa2bdd833874f5fc276140d6cda9bb74ad"

ARTIFACT="release-candidate-1-1"
ZIP_NAME="FunctionGeneratorESP32-v${VERSION}-rc.${RC}.zip"
DIR="$PWD/dist/github-candidates/$ARTIFACT"
ZIP="$DIR/$ZIP_NAME"

echo "=========================================="
echo " FunctionGeneratorESP32 RC1 Verification"
echo "=========================================="

# 1. Check dependencies
for cmd in gh python3 unzip shasum; do
  command -v "$cmd" >/dev/null || {
    echo "Missing dependency: $cmd"
    exit 1
  }
done

# 2. Download original GitHub artifact if needed
mkdir -p "$DIR"

if [[ ! -f "$ZIP" || ! -f "$ZIP.sha256" ]]; then
  echo "Downloading GitHub release candidate..."
  gh run download "$RUN_ID" \
    --repo "$REPO" \
    --name "$ARTIFACT" \
    --dir "$DIR"
fi

# 3. Verify GitHub workflow
echo
echo "=== GitHub workflow ==="

gh run view "$RUN_ID" \
  --repo "$REPO" \
  --json conclusion,headSha \
  --jq '{conclusion,headSha}'

ACTUAL_COMMIT=$(gh run view "$RUN_ID" \
  --repo "$REPO" \
  --json headSha \
  --jq '.headSha')

CONCLUSION=$(gh run view "$RUN_ID" \
  --repo "$REPO" \
  --json conclusion \
  --jq '.conclusion')

[[ "$ACTUAL_COMMIT" == "$EXPECTED_COMMIT" ]] || {
  echo "ERROR: Unexpected source commit."
  exit 1
}

[[ "$CONCLUSION" == "success" ]] || {
  echo "ERROR: GitHub build was not successful."
  exit 1
}

# 4. External checksum
echo
echo "=== External SHA-256 ==="

(
  cd "$DIR"
  shasum -a 256 -c "$ZIP_NAME.sha256"
)

# 5. Extract and verify internal checksums
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

unzip -q "$ZIP" -d "$TMP"

ROOT="$TMP/FunctionGeneratorESP32-v${VERSION}-rc.${RC}"

[[ -d "$ROOT" ]] || {
  echo "ERROR: Unexpected archive structure."
  exit 1
}

echo
echo "=== Internal SHA-256 checks ==="

(
  cd "$ROOT"
  shasum -a 256 -c SHA256SUMS.txt
)

# 6. Verify manifest identity
echo
echo "=== Candidate identity ==="

python3 - "$ROOT/manifest.json" \
  "$VERSION" "$EXPECTED_COMMIT" <<'PY'
import json
import sys

path, version, commit = sys.argv[1:]
with open(path) as f:
    manifest = json.load(f)

assert manifest["project"] == "FunctionGeneratorESP32"
assert manifest["release_type"] == "candidate"
assert manifest["firmware_version"] == version
assert manifest["source_commit"] == commit

print("Firmware:", manifest["firmware_version"])
print("Source commit:", manifest["source_commit"])
print("Release type:", manifest["release_type"])
print("Attempt:", manifest["run_attempt"])
print("Manifest verified.")
PY

# 7. Locate binaries
BIN="$ROOT/firmware/web-esp32dev"

BOOT="$BIN/bootloader.bin"
PART="$BIN/partitions.bin"
APP="$BIN/firmware.bin"

for file in "$BOOT" "$PART" "$APP"; do
  [[ -s "$file" ]] || {
    echo "ERROR: Missing binary: $file"
    exit 1
  }
done

echo
echo "=== Flash plan ==="
echo "Board: Classic ESP32 DevKit"
echo "Firmware: $VERSION RC$RC"
echo
echo "0x1000  bootloader.bin"
echo "0x8000  partitions.bin"
echo "0x10000 firmware.bin"
echo

# These are the standard PlatformIO esp32dev offsets.
# Confirm them against the build configuration.
read -r -p \
  "Have you confirmed these offsets for this build? [yes/no]: " OFFSETS

[[ "$OFFSETS" == "yes" ]] || {
  echo "Stopped. Verify flash offsets before proceeding."
  exit 0
}

# 8. Require an explicitly selected serial port
echo
echo "=== Available serial devices ==="
ls /dev/cu.* 2>/dev/null || true

echo
read -r -p \
  "Enter your ESP32 port (e.g. /dev/cu.usbserial-0001): " PORT

[[ -c "$PORT" ]] || {
  echo "ERROR: Invalid serial device."
  exit 1
}

# 9. Check esptool
python3 -m esptool version || {
  echo
  echo "Install esptool using:"
  echo "python3 -m pip install esptool"
  exit 1
}

echo
echo "=== Verify connected chip ==="

python3 -m esptool \
  --chip esp32 \
  --port "$PORT" \
  chip_id

echo
echo "WARNING:"
echo "Flashing overwrites the selected firmware,"
echo "bootloader and partition-table regions."
echo "Back up flash/settings first if preservation is required."
echo
echo "This script does NOT erase the complete flash."
echo "It does NOT rebuild the firmware."
echo

# 10. Final approval
read -r -p \
  "Flash the verified GitHub RC1 package? Type FLASH: " APPROVAL

[[ "$APPROVAL" == "FLASH" ]] || {
  echo "Flashing cancelled."
  exit 0
}

echo
echo "=== Flashing release candidate ==="

python3 -m esptool \
  --chip esp32 \
  --port "$PORT" \
  --baud 460800 \
  write_flash \
  0x1000 "$BOOT" \
  0x8000 "$PART" \
  0x10000 "$APP"

echo
echo "=========================================="
echo " Flash command completed successfully"
echo "=========================================="
echo
echo "Reset the ESP32."
echo "Open its web interface."
echo "Check Device info reports version $VERSION."
echo
echo "Next: perform hardware validation with"
echo "an oscilloscope and record actual measurements."
echo
echo "GitHub RC: v${VERSION}-rc.${RC}"
echo "Source commit: $EXPECTED_COMMIT"
echo "GitHub run: $RUN_ID"
echo "Archive SHA-256:"
shasum -a 256 "$ZIP"
