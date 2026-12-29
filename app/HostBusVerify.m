// Session-bind host signature checks. See HostBusVerify.h.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <string.h>
#include "HostBusCore.h"
#include "HostBusVerify.h"

static bool verify_with(NSData *key_data, CFStringRef key_type, SecKeyAlgorithm algorithm, NSData *message,
        NSData *signature) {
    SecKeyRef key = SecKeyCreateWithData((__bridge CFDataRef) key_data, (__bridge CFDictionaryRef) @{
        (__bridge id) kSecAttrKeyType: (__bridge id) key_type,
        (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPublic,
    }, NULL);
    if (key == NULL)
        return false;
    bool ok = SecKeyVerifySignature(key, algorithm, (__bridge CFDataRef) message, (__bridge CFDataRef) signature,
            NULL);
    CFRelease(key);
    return ok;
}

bool hb_verify_host_signature(const uint8_t *host_key, size_t host_key_len, const uint8_t *message,
        size_t message_len, const uint8_t *signature, size_t signature_len) {
    struct hb_ssh_pubkey key;
    char algorithm[40];
    const uint8_t *sig;
    size_t sig_len;
    if (host_key == NULL || signature == NULL || message == NULL || message_len == 0 ||
            hb_ssh_parse_pubkey(host_key, host_key_len, &key) < 0 ||
            hb_ssh_parse_signature(signature, signature_len, algorithm, sizeof(algorithm), &sig, &sig_len) < 0)
        return false;
    @autoreleasepool {
        NSData *body = [NSData dataWithBytes:message length:message_len];
        if (strcmp(key.type, "ssh-ed25519") == 0)
            return strcmp(algorithm, "ssh-ed25519") == 0 &&
                hb_ed25519_verify(key.a, key.a_len, sig, sig_len, message, message_len);
        if (strncmp(key.type, "ecdsa-sha2-", 11) == 0) {
            SecKeyAlgorithm verify = strcmp(key.curve, "nistp256") == 0 ?
                    kSecKeyAlgorithmECDSASignatureMessageX962SHA256 : strcmp(key.curve, "nistp384") == 0 ?
                    kSecKeyAlgorithmECDSASignatureMessageX962SHA384 : strcmp(key.curve, "nistp521") == 0 ?
                    kSecKeyAlgorithmECDSASignatureMessageX962SHA512 : NULL;
            uint8_t der[160];
            size_t der_len;
            if (verify == NULL || strcmp(algorithm, key.type) != 0 ||
                    hb_ecdsa_ssh_to_der(sig, sig_len, der, sizeof(der), &der_len) < 0)
                return false;
            return verify_with([NSData dataWithBytes:key.a length:key.a_len], kSecAttrKeyTypeECSECPrimeRandom,
                    verify, body, [NSData dataWithBytes:der length:der_len]);
        }
        if (strcmp(key.type, "ssh-rsa") == 0) {
            SecKeyAlgorithm verify = strcmp(algorithm, "rsa-sha2-256") == 0 ?
                    kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256 : strcmp(algorithm, "rsa-sha2-512") == 0 ?
                    kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA512 : NULL;
            uint8_t der[2200];
            size_t der_len;
            if (verify == NULL || hb_rsa_public_der(key.b, key.b_len, key.a, key.a_len, der, sizeof(der), &der_len) < 0)
                return false;
            return verify_with([NSData dataWithBytes:der length:der_len], kSecAttrKeyTypeRSA, verify, body,
                    [NSData dataWithBytes:sig length:sig_len]);
        }
    }
    return false;
}
