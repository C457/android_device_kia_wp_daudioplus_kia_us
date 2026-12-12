/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cctype>
#include <string>

#include <android-base/properties.h>

#include "property_service.h"
#include "vendor_init.h"

namespace {

std::string format_bt_mac(const std::string& raw) {
    std::string hex;
    hex.reserve(12);

    if (raw.size() == 12) {
        hex = raw;
    } else if (raw.size() == 17) {
        for (size_t i = 0; i < raw.size(); ++i) {
            if ((i % 3) == 2) {
                if (raw[i] != ':') return {};
            } else {
                hex.push_back(raw[i]);
            }
        }
    } else {
        return {};
    }

    bool all_zero = true;
    for (char& c : hex) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isxdigit(uc)) return {};
        if (c != '0') all_zero = false;
        c = static_cast<char>(std::tolower(uc));
    }
    if (all_zero) return {};

    std::string formatted;
    formatted.reserve(17);
    for (size_t i = 0; i < 12; i += 2) {
        if (i != 0) formatted.push_back(':');
        formatted.push_back(hex[i]);
        formatted.push_back(hex[i + 1]);
    }
    return formatted;
}

}  // namespace

void vendor_load_properties() {
    std::string btaddr = android::base::GetProperty("ro.boot.btaddr", "");
    std::string formatted = format_bt_mac(btaddr);
    if (!formatted.empty()) {
        android::init::property_set("ro.boot.btmacaddr", formatted);
    }
}
