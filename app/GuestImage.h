#ifndef GUEST_IMAGE_H
#define GUEST_IMAGE_H

// Image and movie work the app does for guest commands and for files shared
// to Termios (GuestImage.m): termios pick and convert-image, termios ocr and
// barcode, termios clipboard images, and the Shared Photos settings.
//
// Decoders run in the app's own process, so what reaches them is bounded:
// bytes a Linux program supplied are opened only when their first bytes and
// ImageIO's own reading of the type name one of a few common formats; no
// image above GUEST_IMAGE_DECODE_PIXEL_LIMIT is decoded; and image work runs
// one job at a time per slot (below). Foundation, ImageIO and AVFoundation only, so
// tests/guest-commands/image.m runs this file on macOS.

#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <stdbool.h>
#import "GuestPure.h"

// Bytes read from a guest file or stdin for an image.
#define GUEST_IMAGE_INPUT_LIMIT ((size_t) 32 << 20)
// Images with more pixels than this are not decoded (camera photos are at
// most 48 MP; larger panoramas are refused rather than risk the app's memory).
#define GUEST_IMAGE_DECODE_PIXEL_LIMIT 64e6
// Images written are scaled down to at most this many pixels.
#define GUEST_IMAGE_OUTPUT_PIXEL_LIMIT 50e6

// Where image bytes come from. FROM_GUEST: a Linux program supplied them
// (convert-image, ocr, barcode, clipboard set, an image on the clipboard):
// only JPEG, PNG, HEIC/HEIF, GIF and WebP are opened. FROM_USER:
// a file the user picked or shared: any still image type ImageIO reads.
enum guest_image_origin { GUEST_IMAGE_FROM_GUEST, GUEST_IMAGE_FROM_USER };

// The image types FROM_GUEST bytes may have, as ImageIO names them.
bool guest_image_type_allowed(CFStringRef type);
// An image source after the checks for origin; NULL with *error. Opening
// reads the header only.
CGImageSourceRef guest_image_open_data(NSData *data, enum guest_image_origin origin, NSString **error);
CGImageSourceRef guest_image_open_file(NSURL *file, enum guest_image_origin origin, NSString **error);

// Image work holds a slot from before it reads its input until it has
// written its output, so the memory image work holds is bounded whatever
// guest programs do. Two slots: one for work Linux programs ask for
// (convert-image, ocr, barcode, clipboard images), with at most
// GUEST_IMAGE_GUEST_WAITERS waiting in line and the rest refused; one for
// the user's own actions (shared and dropped files, termios pick), which
// therefore never wait behind Linux programs. Each line is first come,
// first served. A waiter on a guest thread stops when its command is
// cancelled: set the check once at startup (guest_cancelled).
enum guest_image_work { GUEST_IMAGE_WORK_GUEST, GUEST_IMAGE_WORK_USER };
enum guest_image_slot {
    GUEST_IMAGE_SLOT_TAKEN, GUEST_IMAGE_SLOT_BUSY, GUEST_IMAGE_SLOT_TIMEOUT, GUEST_IMAGE_SLOT_CANCELLED,
};
#define GUEST_IMAGE_GUEST_WAITERS 4
#define GUEST_IMAGE_USER_WAITERS 16
void guest_image_set_cancel_check(bool (*check)(void));
// Waits up to seconds (<= 0: no limit) for the slot.
enum guest_image_slot guest_image_slot_take(enum guest_image_work work, double seconds);
void guest_image_slot_release(enum guest_image_work work);
// The message for a slot that was not taken.
const char *guest_image_slot_failure(enum guest_image_slot result);

// The caller holds a slot. Converts per options and returns the new file's
// bytes, with *written the
// format written (KEEP: the source's own). nil with *error when it cannot be
// done; nil without an error when the options change nothing for this image.
//   - A conversion or scaling is upright, at most max_edge on its longer
//     side and GUEST_IMAGE_OUTPUT_PIXEL_LIMIT in all, carries only the
//     metadata of guest_image_safe_properties, and is flattened onto white
//     when JPEG is written from an image with transparency.
//   - strip_location alone never re-encodes: the file is copied without
//     GPS, IPTC and XMP place names, serial numbers and the owner's name
//     (guest_image_removed_tags), pixels and all other metadata unchanged.
//     When ImageIO cannot copy the format that way, it fails, and the caller
//     keeps the original.
NSData *guest_image_process(CGImageSourceRef source, const struct guest_image_options *options,
        enum guest_image_format *written, NSString **error);
// The same for a file the user picked or shared (the caller holds the user
// slot).
NSData *guest_image_process_file(NSURL *file, const struct guest_image_options *options,
        enum guest_image_format *written, NSString **error);
// The metadata tags (XMP paths, which ImageIO maps to EXIF and IPTC) that
// strip_location removes besides GPS.
NSArray<NSString *> *guest_image_removed_tags(void);

// Whether a host file is a still image: by its extension, or else by its
// first bytes (guest_image_magic).
bool guest_image_is_still(NSURL *file);
// Whether a host file is a movie (QuickTime, MPEG-4 and the like), by its
// extension.
bool guest_media_is_movie(NSURL *file);
// Copies a movie to output (which must not exist) without its location and
// other identifying metadata, without re-encoding: AVFoundation's pass-
// through export with its sharing metadata filter, then reads the copy back
// (guest_movie_has_location). False with *error.
bool guest_movie_strip_location(NSURL *input, NSURL *output, NSString **error);
// Whether a movie carries location metadata in any format AVFoundation
// reads: the file's and each track's metadata, and the identifiers of timed
// metadata tracks.
bool guest_movie_has_location(NSURL *movie);

#endif
