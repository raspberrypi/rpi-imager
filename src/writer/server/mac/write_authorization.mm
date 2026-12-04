// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "write_authorization.h"

#include <cstring>

namespace rpi_imager::writer {

NSDictionary* writeDiskRightDefinition() {
    return @{
        @"class": @"user",
        @"group": @"admin",
        @"session-owner": @YES,
        @"authenticate-user": @YES,
        // Root can write any disk already; this keeps `sudo rpi-imager --cli`
        // usable where nobody can answer a prompt.
        @"allow-root": @YES,
        @"shared": @NO,
        @"timeout": @0,
    };
}

bool isWriteDiskRight(NSDictionary* found) {
    if (![found isKindOfClass:[NSDictionary class]]) {
        return false;
    }
    NSDictionary* want = writeDiskRightDefinition();
    for (NSString* key in want) {
        if (![found[key] isEqual:want[key]]) {
            return false;
        }
    }
    return true;
}

namespace {

bool rightIsInstalled() {
    CFDictionaryRef found = NULL;
    if (AuthorizationRightGet(kWriteDiskRight, &found) != errAuthorizationSuccess || !found) {
        return false;
    }
    return isWriteDiskRight(CFBridgingRelease(found));
}

} // namespace

bool ensureWriteDiskRight(std::string& why) {
    if (rightIsInstalled()) {
        return true;
    }
    AuthorizationRef self = NULL;
    OSStatus status = AuthorizationCreate(NULL, NULL, kAuthorizationFlagDefaults, &self);
    if (status == errAuthorizationSuccess) {
        status = AuthorizationRightSet(
            self, kWriteDiskRight, (__bridge CFDictionaryRef)writeDiskRightDefinition(),
            CFSTR("Raspberry Pi Imager wants to erase and write a disk."), NULL, NULL);
        AuthorizationFree(self, kAuthorizationFlagDefaults);
    }
    if (status != errAuthorizationSuccess || !rightIsInstalled()) {
        why = "the write-disk right is not as the helper defines it (status "
              + std::to_string(status) + ")";
        return false;
    }
    return true;
}

OSStatus authenticateForDisk(NSData* external_form, const std::string& disk) {
    AuthorizationExternalForm form;
    if (![external_form isKindOfClass:[NSData class]] || external_form.length != sizeof(form)) {
        return errAuthorizationInvalidRef;
    }
    std::memcpy(&form, external_form.bytes, sizeof(form));
    AuthorizationRef client = NULL;
    OSStatus status = AuthorizationCreateFromExternalForm(&form, &client);
    if (status != errAuthorizationSuccess) {
        return status;
    }

    const std::string prompt = "Raspberry Pi Imager wants to erase and write " + disk + ".";
    AuthorizationItem right = {kWriteDiskRight, 0, NULL, 0};
    AuthorizationRights rights = {1, &right};
    AuthorizationItem text = {kAuthorizationEnvironmentPrompt, prompt.size(),
                              const_cast<char*>(prompt.data()), 0};
    AuthorizationEnvironment environment = {1, &text};
    status = AuthorizationCopyRights(
        client, &rights, &environment,
        kAuthorizationFlagInteractionAllowed | kAuthorizationFlagExtendRights, NULL);
    // Frees our reference only; the client's own is untouched.
    AuthorizationFree(client, kAuthorizationFlagDefaults);
    return status;
}

} // namespace rpi_imager::writer
