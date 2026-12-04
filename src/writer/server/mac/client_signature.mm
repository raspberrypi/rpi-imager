// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "client_signature.h"

namespace rpi_imager::writer {

std::string clientSignatureFault(std::uint32_t signing_flags, NSDictionary* entitlements) {
    // Without the hardened runtime, DYLD_INSERT_LIBRARIES works.
    if ((signing_flags & kSecCodeSignatureRuntime) == 0) {
        return "no hardened runtime";
    }
    // Each of these reopens what the hardened runtime closes.
    for (NSString* key in @[
             @"com.apple.security.cs.disable-library-validation",
             @"com.apple.security.cs.allow-dyld-environment-variables",
             @"com.apple.security.cs.disable-executable-page-protection",
             @"com.apple.security.get-task-allow",
         ]) {
        id value = entitlements[key];
        if ([value isKindOfClass:[NSNumber class]] && [value boolValue]) {
            return std::string("entitlement ") + key.UTF8String;
        }
    }
    return {};
}

std::string clientSignatureFault(SecStaticCodeRef code) {
    CFDictionaryRef info = NULL;
    if (SecCodeCopySigningInformation(
            code, kSecCSSigningInformation | kSecCSRequirementInformation, &info) != errSecSuccess
        || !info) {
        return "no signing information";
    }
    NSDictionary* dict = CFBridgingRelease(info);
    NSNumber* flags = dict[(__bridge NSString*)kSecCodeInfoFlags];
    if (![flags isKindOfClass:[NSNumber class]]) {
        return "no signing flags";
    }
    NSDictionary* entitlements = dict[(__bridge NSString*)kSecCodeInfoEntitlementsDict];
    if (entitlements && ![entitlements isKindOfClass:[NSDictionary class]]) {
        return "unreadable entitlements";
    }
    return clientSignatureFault(flags.unsignedIntValue, entitlements);
}

} // namespace rpi_imager::writer
