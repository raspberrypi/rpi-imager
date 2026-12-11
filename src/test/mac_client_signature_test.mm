// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// A client signed by the right team is still refused if its signature lets
// other code be loaded into it.

#include <catch2/catch_test_macros.hpp>

#include "client_signature.h"

#include <cstdlib>

using rpi_imager::writer::clientSignatureFault;

TEST_CASE("A client must have the hardened runtime", "[privileged][macos][security]")
{
    CHECK(clientSignatureFault(kSecCodeSignatureRuntime, nil).empty());
    CHECK(clientSignatureFault(kSecCodeSignatureRuntime, @{}).empty());
    CHECK(clientSignatureFault(0, nil) == "no hardened runtime");
    CHECK(clientSignatureFault(kSecCodeSignatureLibraryValidation, nil) == "no hardened runtime");
}

TEST_CASE("Entitlements that admit other code are refused", "[privileged][macos][security]")
{
    for (NSString* key in @[
             @"com.apple.security.cs.disable-library-validation",
             @"com.apple.security.cs.allow-dyld-environment-variables",
             @"com.apple.security.cs.disable-executable-page-protection",
             @"com.apple.security.get-task-allow",
         ]) {
        INFO(key.UTF8String);
        CHECK_FALSE(clientSignatureFault(kSecCodeSignatureRuntime, @{key: @YES}).empty());
        CHECK(clientSignatureFault(kSecCodeSignatureRuntime, @{key: @NO}).empty());
    }
    CHECK(clientSignatureFault(kSecCodeSignatureRuntime,
                               @{@"com.apple.security.cs.allow-jit": @YES,
                                 @"com.apple.security.device.usb": @YES}).empty());
}

// RPI_IMAGER_CLIENT_APP=/Applications/Raspberry\ Pi\ Imager.app checks a real
// client, so a release is not locked out of its own helper.
TEST_CASE("A named client bundle is acceptable", "[privileged][macos][security]")
{
    const char* path = std::getenv("RPI_IMAGER_CLIENT_APP");
    if (!path) {
        SKIP("RPI_IMAGER_CLIENT_APP is not set");
    }
    NSURL* url = [NSURL fileURLWithPath:@(path)];
    SecStaticCodeRef code = NULL;
    REQUIRE(SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code)
            == errSecSuccess);
    const std::string fault = clientSignatureFault(code);
    CFRelease(code);
    INFO(fault);
    CHECK(fault.empty());
}
