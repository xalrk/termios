#ifndef GUEST_JIT_PURE_H
#define GUEST_JIT_PURE_H

// Foundation-only helpers for termios jit-exec: the TLP1 container as
// Foundation objects, and strict checks of the messages the runner page
// posts to the app. No UIKit, WebKit or kernel state, so
// tools/wasm-lane/tests/native/pure_test.m tests them on a Mac.

#import <Foundation/Foundation.h>
#include "GuestJitCore.h"

// The largest message the page may post, counted over its strings.
#define JIT_MESSAGE_LIMIT ((NSUInteger) 40 << 20)

// Decodes a TLP1 container: its JSON header (a dictionary) and its blobs by
// hash. Each blob must lie inside the data and match its SHA-256 when
// verify is true. Returns nil and sets *error on any problem.
NSDictionary *jit_pack_decode(NSData *data, BOOL verify, NSDictionary<NSString *, NSData *> **blobs, NSString **error);
// Encodes header (JSON-compatible; "blobs" is replaced) and the blobs.
NSData *jit_pack_encode(NSDictionary *header, NSDictionary<NSString *, NSData *> *blobs);
// SHA-256 of data as lowercase hex (CommonCrypto).
NSString *jit_sha256_hex(NSData *data);

// Checks a request header from the guest: protocol 1, kind "request", a
// known tool, string args, an absolute cwd, a dictionary of string env and
// options, and either a manifest (files, roots) or a collect section. Returns
// nil when valid, else the reason.
NSString *jit_check_request(NSDictionary *header);

// Checks one message the page posted (the body of a WKScriptMessage) for the
// job with id job (nil when no job is running). Returns a copy holding only
// the fields the protocol defines, with the expected types and sizes, or nil
// with *error set. Messages for another job are refused.
NSDictionary *jit_check_page_message(id body, NSString *job, NSString **error);

#endif
