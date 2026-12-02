#ifndef GUEST_IMAGE_H
#define GUEST_IMAGE_H

// Image and movie work the app does for guest commands and for files shared
// to Termios (GuestImage.m): termios pick and convert-image, termios ocr and
// barcode, termios clipboard images, and the Shared Photos settings.
//
// Decoders run in the app's own process, so what reaches them is bounded:
// bytes a Linux program supplied are opened only when their first bytes and
// ImageIO's own reading of the type name one of a few common formats; no
// image above GUEST_IMAGE_DECODE_PIXEL_LIMIT is decoded; and one decode runs
// at a time in the whole app. Foundation, ImageIO and AVFoundation only, so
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
// only JPEG, PNG, HEIC/HEIF, GIF, WebP, TIFF and BMP are opened. FROM_USER:
// a file the user picked or shared: any still image type ImageIO reads.
enum guest_image_origin { GUEST_IMAGE_FROM_GUEST, GUEST_IMAGE_FROM_USER };

// The image types FROM_GUEST bytes may have, as ImageIO names them.
bool guest_image_type_allowed(CFStringRef type);
// An image source after the checks for origin; NULL with *error. Opening
// reads the header only.
CGImageSourceRef guest_image_open_data(NSData *data, enum guest_image_origin origin, NSString **error);
CGImageSourceRef guest_image_open_file(NSURL *file, enum guest_image_origin origin, NSString **error);

// One decode or encode at a time in the app. A caller on a guest thread
// stops waiting when the command is cancelled: set the check once at
// startup (guest_cancelled); begin then returns false.
void guest_image_set_cancel_check(bool (*check)(void));
bool guest_image_decode_begin(void);
void guest_image_decode_end(void);

// Converts per options and returns the new file's bytes, with *written the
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
// The same for a file the user picked or shared.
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
// through export with its sharing metadata filter. False with *error.
bool guest_movie_strip_location(NSURL *input, NSURL *output, NSString **error);

#endif
