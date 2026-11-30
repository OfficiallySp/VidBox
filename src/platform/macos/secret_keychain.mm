// common.h's password store on macOS: the user's login Keychain (generic password items).
// The settings file keeps only "keychain:<id>"; the password itself lives in the Keychain.
#include "common.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>

static NSString* const kService = @"VidBox KVM password";

static NSDictionary* Query(NSString* account) {
  return @{
    (id)kSecClass : (id)kSecClassGenericPassword,
    (id)kSecAttrService : kService,
    (id)kSecAttrAccount : account,
  };
}

bool CanProtectStrings() { return true; }

std::string ProtectString(const std::string& plain) {
  @autoreleasepool {
    NSString* account = [NSUUID UUID].UUIDString;
    NSMutableDictionary* q = [Query(account) mutableCopy];
    q[(id)kSecValueData] = [NSData dataWithBytes:plain.data() length:plain.size()];
    q[(id)kSecAttrAccessible] = (id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    OSStatus st = SecItemAdd((__bridge CFDictionaryRef)q, nullptr);
    if (st != errSecSuccess) {
      LogF("keychain: storing the password failed (%d)", int(st));
      return {};
    }
    return std::string("keychain:") + account.UTF8String;
  }
}

std::string UnprotectString(const std::string& stored) {
  if (stored.rfind("keychain:", 0) != 0) return {};  // a Windows DPAPI blob copied over, or empty
  @autoreleasepool {
    NSMutableDictionary* q = [Query([NSString stringWithUTF8String:stored.c_str() + 9]) mutableCopy];
    q[(id)kSecReturnData] = @YES;
    q[(id)kSecMatchLimit] = (id)kSecMatchLimitOne;
    CFTypeRef result = nullptr;
    OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &result);
    if (st != errSecSuccess || !result) {
      LogF("keychain: reading the password failed (%d)", int(st));
      return {};
    }
    NSData* data = (__bridge_transfer NSData*)result;
    return std::string(static_cast<const char*>(data.bytes), data.length);
  }
}
