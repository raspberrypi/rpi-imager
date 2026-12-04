// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// What the helper demands of a client's signature beyond who signed it.

#pragma once

#include <Foundation/Foundation.h>
#include <Security/Security.h>

#include <cstdint>
#include <string>

namespace rpi_imager::writer {

// Empty if a client signed with these flags and entitlements may connect,
// else the reason it may not. The designated requirement names the signer;
// this refuses a correctly signed client that other code can be loaded into,
// which would then speak to the helper under Imager's identity.
std::string clientSignatureFault(std::uint32_t signing_flags, NSDictionary* entitlements);

// The same, for running or on-disk code.
std::string clientSignatureFault(SecStaticCodeRef code);

} // namespace rpi_imager::writer
