/*
 * SPDX-License-Identifier: Apache-2.0
 */

#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#include <stdlib.h>
#include "ssid_helper.h"
#include "../wlan_security.h"

const char *rpiimager_current_ssid_cstr()
{
    @autoreleasepool {
        // CWWiFiClient default client
        CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
        if (!client) { NSLog(@"rpi-imager CoreWLAN: no sharedWiFiClient"); return NULL; }

        // Try default interface first (may be nil on some systems)
        CWInterface *iface = [client interface];
        if (iface) {
            NSString *ssid = [iface ssid];
            if (ssid && [ssid length] > 0) {
                NSLog(@"rpi-imager CoreWLAN default interface %@ SSID: %@", iface.interfaceName, ssid);
                const char *utf8 = [ssid UTF8String];
                if (!utf8) return NULL;
                size_t len = strlen(utf8);
                char *dup = (char *)malloc(len + 1);
                if (!dup) return NULL;
                memcpy(dup, utf8, len + 1);
                return dup;
            } else {
                NSLog(@"rpi-imager CoreWLAN default interface %@ has no SSID", iface.interfaceName);
            }
        } else {
            NSLog(@"rpi-imager CoreWLAN: default interface is nil, enumerating interfaces");
        }

        // Enumerate all Wi-Fi interfaces as fallback
        NSArray<CWInterface*> *ifaces = [client interfaces];
        if (!ifaces || [ifaces count] == 0) {
            NSLog(@"rpi-imager CoreWLAN: no interfaces found");
            return NULL;
        }

        for (CWInterface *it in ifaces) {
            NSString *ssid = [it ssid];
            NSLog(@"rpi-imager CoreWLAN interface %@ power:%@ active:%@ ssid:%@",
                  it.interfaceName,
                  it.powerOn ? @"on" : @"off",
                  it.serviceActive ? @"yes" : @"no",
                  ssid ? ssid : @"<none>");
            if (ssid && [ssid length] > 0) {
                const char *utf8 = [ssid UTF8String];
                if (!utf8) continue;
                size_t len = strlen(utf8);
                char *dup = (char *)malloc(len + 1);
                if (!dup) return NULL;
                memcpy(dup, utf8, len + 1);
                return dup;
            }
        }

        // Final attempt: use networksetup -getairportnetwork <iface>
        for (CWInterface *it in ifaces) {
            @try {
                NSTask *task = [[NSTask alloc] init];
                task.launchPath = @"/usr/sbin/networksetup";
                task.arguments = @[@"-getairportnetwork", it.interfaceName ?: @"en0"];
                NSPipe *pipe = [NSPipe pipe];
                task.standardOutput = pipe;
                task.standardError = [NSPipe pipe];
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 101300
                [task setExecutableURL:[NSURL fileURLWithPath:task.launchPath]];
                [task launchAndReturnError:nil];
#else
                [task launch];
#endif
                [task waitUntilExit];
                NSData *data = [[pipe fileHandleForReading] readDataToEndOfFile];
                NSString *outStr = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
                if (outStr.length > 0) {
                    // Expected: "Current Wi-Fi Network: <SSID>" or "You are not associated ..."
                    NSRange range = [outStr rangeOfString:@"Current Wi-Fi Network: "];
                    if (range.location != NSNotFound) {
                        NSString *ssid = [outStr substringFromIndex:range.location + range.length];
                        ssid = [ssid stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                        if (ssid.length > 0) {
                            NSLog(@"rpi-imager networksetup %@ -> %@", it.interfaceName, ssid);
                            const char *utf8 = [ssid UTF8String];
                            if (!utf8) continue;
                            size_t len = strlen(utf8);
                            char *dup = (char *)malloc(len + 1);
                            if (!dup) return NULL;
                            memcpy(dup, utf8, len + 1);
                            return dup;
                        }
                    } else {
                        NSLog(@"rpi-imager networksetup %@ -> %@", it.interfaceName, outStr);
                    }
                }
            } @catch (NSException *ex) {
                NSLog(@"rpi-imager networksetup exception: %@", ex);
            }
        }

        // Nothing found
        return NULL;
    }
}



static unsigned akmsOfNetwork(CWNetwork *n)
{
    unsigned akms = 0;
    if ([n supportsSecurity:kCWSecurityNone])
        akms |= rpi_wlan::AkmOpen;
    if ([n supportsSecurity:kCWSecurityWPAPersonal] || [n supportsSecurity:kCWSecurityWPAPersonalMixed]
        || [n supportsSecurity:kCWSecurityWPA2Personal] || [n supportsSecurity:kCWSecurityWPA3Transition])
        akms |= rpi_wlan::AkmPsk;
    if ([n supportsSecurity:kCWSecurityWPA3Personal] || [n supportsSecurity:kCWSecurityWPA3Transition])
        akms |= rpi_wlan::AkmSae;
    if ([n supportsSecurity:kCWSecurityWEP] || [n supportsSecurity:kCWSecurityDynamicWEP]
        || [n supportsSecurity:kCWSecurityEnterprise] || [n supportsSecurity:kCWSecurityWPA3Enterprise]
        || [n supportsSecurity:kCWSecurityOWE] || [n supportsSecurity:kCWSecurityOWETransition])
        akms |= rpi_wlan::AkmOther;
    return akms;
}

unsigned rpiimager_akms_for_ssid(const char *ssid_utf8)
{
    @autoreleasepool {
        if (!ssid_utf8 || !*ssid_utf8)
            return 0;
        NSString *want = [NSString stringWithUTF8String:ssid_utf8];
        CWInterface *iface = [[CWWiFiClient sharedWiFiClient] interface];
        if (!want || !iface)
            return 0;

        // Cached results cost nothing; a scan blocks for a second or two.
        NSSet<CWNetwork *> *networks = [iface cachedScanResults];
        unsigned akms = 0;
        for (CWNetwork *n in networks)
            if ([n.ssid isEqualToString:want])
                akms |= akmsOfNetwork(n);
        if (akms == 0) {
            NSError *err = nil;
            networks = [iface scanForNetworksWithName:want error:&err];
            if (err)
                NSLog(@"rpi-imager CoreWLAN scan failed: %@", err);
            for (CWNetwork *n in networks)
                akms |= akmsOfNetwork(n);
        }
        return akms;
    }
}
