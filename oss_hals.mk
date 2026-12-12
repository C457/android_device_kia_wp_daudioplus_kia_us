# Copyright (C) 2026 The LineageOS Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Single source of truth for enabling/disabling Telechips TCC897x OSS HALs.
# Included by device.mk, BoardConfig.mk, and vendor-blobs.mk so flipping any
# flag back to false restores the corresponding stock blob and shim cleanly.
TARGET_USE_OSS_TCC_GRALLOC := true
TARGET_USE_OSS_TCC_HWCOMPOSER := true
TARGET_USE_OSS_TCC_STAGEFRIGHTHW := true
TARGET_USE_OSS_TCC_PMAP := true
TARGET_USE_OSS_TCC_OMXCORE := true
TARGET_USE_OSS_TCC_AUDIO := true
TARGET_USE_OSS_TCC_CAMERA := true
TARGET_USE_OSS_TCC_GPS := true
TARGET_USE_OSS_TCC_LIGHTS := true
