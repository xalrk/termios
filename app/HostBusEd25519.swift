// Ed25519 signature verification for the host bus SSH agent's session-bind
// check (HostBusVerify.h). The Security framework has no Ed25519; CryptoKit's
// is Swift-only, so this exports it to C.
import CryptoKit
import Foundation

@_cdecl("hb_ed25519_verify")
public func hbEd25519Verify(_ key: UnsafePointer<UInt8>?, _ keyLength: Int, _ signature: UnsafePointer<UInt8>?,
        _ signatureLength: Int, _ message: UnsafePointer<UInt8>?, _ messageLength: Int) -> Bool {
    guard let key = key, let signature = signature, keyLength == 32, signatureLength == 64, messageLength >= 0 else {
        return false
    }
    guard let publicKey = try? Curve25519.Signing.PublicKey(rawRepresentation: Data(bytes: key, count: keyLength)) else {
        return false
    }
    let body = message.map { Data(bytes: $0, count: messageLength) } ?? Data()
    return publicKey.isValidSignature(Data(bytes: signature, count: signatureLength), for: body)
}
