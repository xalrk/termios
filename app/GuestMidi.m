// termios midi: MIDI 1.0 instruments connected to the phone, through CoreMIDI
// (no entitlement, no iOS prompt). Listing them, receiving from them and
// sending to them ask for the midi capability (docs/GUEST_POLICY.md), since
// the instruments are outside the guest. Bluetooth LE MIDI pairing and
// network sessions are not provided.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <CoreMIDI/CoreMIDI.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

// Lines a monitor holds for a slow reader; past this many it drops the
// oldest that it has not begun to write.
#define MIDI_QUEUE_MAX 10000
#define MIDI_NOTE_DEFAULT_MS 500
#define MIDI_NOTE_MAX_MS 10000
// The loopback exists only in builds with the self-test (SelfTest.m: the
// simulator, and device builds that define TERMIOS_DEVICE_SELF_TEST), and
// there only in a launch with its argument, which only development tools
// pass.
#if TARGET_OS_SIMULATOR || defined(TERMIOS_DEVICE_SELF_TEST)
#define MIDI_LOOPBACK 1
#define MIDI_SELF_TEST_ARGUMENT @"--termios-self-test"
#endif

// Written only on the setup queue (run_setup): the app's one CoreMIDI client
// and output port, created on first use and kept for the life of the app,
// and the loopback pair that only a self-test launch creates, on request.
// MIDISend only queues packets: a port disposed right after it can take them
// along unsent, so commands never create or dispose an output port of their
// own. When the MIDI server restarts, both stop working; a command that
// meets one of the errors of guest_midi_server_gone makes them again, once,
// and retries. The old ones are left alone, since a monitor may still hold a
// port of the old client.
static MIDIClientRef client;
static MIDIPortRef output_port;
static MIDIEndpointRef loopback_source, loopback_destination;

// guest_midi_server_gone (GuestPure.m) names these by number.
_Static_assert(kMIDIInvalidClient == -10830 && kMIDIInvalidPort == -10831 && kMIDINoCurrentSetup == -10837 &&
        kMIDIMessageSendErr == -10838 && kMIDIServerStartErr == -10839, "CoreMIDI error numbers");

static void usage(int fd, const char *name) {
    dprintf(fd, "usage: %s list [--json]\n"
            "       %s monitor [--json] [SOURCE]\n"
            "       %s send DESTINATION HEX...\n"
            "       %s send DESTINATION --note N [--velocity V] [--channel C] [--ms D]\n", name, name, name, name);
}

// The first client the app creates starts the system's MIDI server, which
// can take many seconds on a cold start, so setup runs on its own serial
// queue and never on the main thread. MIDIClientCreateWithBlock has no
// thread requirement: its notification block runs on an arbitrary thread
// (only MIDIClientCreate delivers notifications on the run loop it was
// called on).
#define MIDI_SETUP_WAIT 30

static dispatch_queue_t setup_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("termios.midi.setup", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

// Runs block on the setup queue, after any setup already queued (a client
// still being created for another command, for one), and waits for it up to
// MIDI_SETUP_WAIT seconds or until the command is cancelled. 0 once it has
// run; otherwise the exit status, after a message. A block the command
// stopped waiting for still runs to its end.
static int run_setup(int stderr_fd, const char *name, void (^block)(void)) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(setup_queue(), ^{
        block();
        dispatch_semaphore_signal(done);
    });
    if (guest_wait(done, MIDI_SETUP_WAIT))
        return 0;
    if (guest_cancelled())
        return 1;
    dprintf(stderr_fd, "%s: CoreMIDI is still starting (no answer in %d s); try again\n", name, MIDI_SETUP_WAIT);
    return GUEST_EXIT_TIMEOUT;
}

// 0 once the client and output port exist, otherwise the exit status after a
// message. rebuild: make them again after the server was lost, unless
// another command already has. Both are made before either is kept: a
// client whose port fails is disposed, so none is left half made.
static int ensure_client(int stderr_fd, const char *name, bool rebuild) {
    MIDIClientRef stale = rebuild ? client : 0;
    __block OSStatus status = noErr;
    __block bool ready = false;
    int waited = run_setup(stderr_fd, name, ^{
        if (stale != 0 && client == stale) {
            client = 0;
            output_port = 0;
            loopback_source = loopback_destination = 0;
        }
        if (client == 0) {
            MIDIClientRef made = 0;
            MIDIPortRef port = 0;
            status = MIDIClientCreateWithBlock(CFSTR("Termios"), &made, ^(const MIDINotification *message) {});
            if (status == noErr && made != 0)
                status = MIDIOutputPortCreate(made, CFSTR("Termios send"), &port);
            if (status == noErr && made != 0 && port != 0) {
                output_port = port;
                client = made;
            } else if (made != 0) {
                MIDIClientDispose(made);
            }
        }
        ready = client != 0 && output_port != 0;
    });
    if (waited != 0)
        return waited;
    if (!ready) {
        dprintf(stderr_fd, "%s: CoreMIDI is not available (%d)\n", name, (int) status);
        return 1;
    }
    return 0;
}

static NSString *string_property(MIDIObjectRef object, CFStringRef property) {
    CFStringRef value = NULL;
    if (MIDIObjectGetStringProperty(object, property, &value) != noErr || value == NULL)
        return nil;
    return CFBridgingRelease(value);
}

static NSString *endpoint_name(MIDIEndpointRef endpoint) {
    return string_property(endpoint, kMIDIPropertyDisplayName) ?: string_property(endpoint, kMIDIPropertyName) ?: @"";
}

static bool is_loopback(MIDIEndpointRef endpoint) {
    return endpoint != 0 && (endpoint == loopback_source || endpoint == loopback_destination);
}

static NSArray<NSNumber *> *endpoints(bool sources) {
    NSMutableArray *found = [NSMutableArray array];
    ItemCount count = sources ? MIDIGetNumberOfSources() : MIDIGetNumberOfDestinations();
    for (ItemCount i = 0; i < count; i++) {
        MIDIEndpointRef endpoint = sources ? MIDIGetSource(i) : MIDIGetDestination(i);
        [found addObject:@(endpoint)];
    }
    return found;
}

static NSDictionary *endpoint_json(MIDIEndpointRef endpoint, NSUInteger index) {
    SInt32 identifier = 0, offline = 0;
    MIDIObjectGetIntegerProperty(endpoint, kMIDIPropertyUniqueID, &identifier);
    MIDIObjectGetIntegerProperty(endpoint, kMIDIPropertyOffline, &offline);
    return @{@"index": @(index), @"name": endpoint_name(endpoint),
            @"manufacturer": string_property(endpoint, kMIDIPropertyManufacturer) ?: [NSNull null],
            @"model": string_property(endpoint, kMIDIPropertyModel) ?: [NSNull null],
            @"id": @(identifier), @"offline": @(offline != 0), @"termios_loopback": @(is_loopback(endpoint))};
}

// An endpoint by its index in termios midi list or its name (case does not
// matter). 0 with a message on stderr when none or several match.
static MIDIEndpointRef find_endpoint(const char *spec, bool sources, int stderr_fd, const char *name) {
    NSArray<NSNumber *> *all = endpoints(sources);
    const char *kind = sources ? "source" : "destination";
    char *end = NULL;
    unsigned long index = strtoul(spec, &end, 10);
    if (spec[0] >= '0' && spec[0] <= '9' && *end == '\0') {
        if (index < all.count)
            return (MIDIEndpointRef) all[index].unsignedIntValue;
        dprintf(stderr_fd, "%s: no MIDI %s %s; termios midi list shows them\n", name, kind, spec);
        return 0;
    }
    NSString *wanted = guest_string(spec);
    MIDIEndpointRef match = 0;
    int matches = 0;
    for (NSNumber *value in all) {
        MIDIEndpointRef endpoint = (MIDIEndpointRef) value.unsignedIntValue;
        if ([endpoint_name(endpoint) caseInsensitiveCompare:wanted] == NSOrderedSame) {
            match = endpoint;
            matches++;
        }
    }
    if (matches == 1)
        return match;
    dprintf(stderr_fd, matches == 0 ? "%s: no MIDI %s is named %s; termios midi list shows them\n" :
            "%s: several MIDI %ss are named %s; give the index from termios midi list\n", name, kind, spec);
    return 0;
}

static bool write_text(int fd, NSString *text) {
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    const char *bytes = data.bytes;
    size_t remaining = data.length;
    while (remaining > 0) {
        ssize_t written = write(fd, bytes, remaining);
        if (written < 0 && errno == EINTR) {
            if (guest_cancelled())
                return false;
            continue;
        }
        if (written <= 0)
            return false;
        bytes += written;
        remaining -= (size_t) written;
    }
    return true;
}

// --- list ---

static int list_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {{"json", "-j", false}, {NULL, NULL, false}};
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "", long_options, mapped);
    __block bool json = false;
    char *positional[argc > 0 ? argc : 1];
    if (guest_parse_options(argc, mapped, "j", ^bool(char option, const char *value) {
        json = true;
        return true;
    }, positional) != 0) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int unavailable = ensure_client(stderr_fd, name, false);
    if (unavailable)
        return unavailable;
    NSArray<NSNumber *> *sources = endpoints(true), *destinations = endpoints(false);
    // Nothing to reveal (no instrument, or only the self-test's loopback):
    // no prompt.
    NSUInteger outside = 0;
    for (NSNumber *value in [sources arrayByAddingObjectsFromArray:destinations])
        outside += is_loopback((MIDIEndpointRef) value.unsignedIntValue) ? 0 : 1;
    if (outside > 0) {
        NSString *detail = [NSString stringWithFormat:@"list the MIDI instruments: %lu sources, %lu destinations",
                (unsigned long) sources.count, (unsigned long) destinations.count];
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_MIDI, "", detail.UTF8String);
        if (denied)
            return denied;
    }
    NSMutableArray *source_list = [NSMutableArray array], *destination_list = [NSMutableArray array];
    for (NSUInteger i = 0; i < sources.count; i++)
        [source_list addObject:endpoint_json((MIDIEndpointRef) sources[i].unsignedIntValue, i)];
    for (NSUInteger i = 0; i < destinations.count; i++)
        [destination_list addObject:endpoint_json((MIDIEndpointRef) destinations[i].unsignedIntValue, i)];
    if (json) {
        guest_print_json(stdout_fd, @{@"sources": source_list, @"destinations": destination_list});
        return 0;
    }
    NSMutableString *text = [NSMutableString string];
    for (NSArray *list in @[source_list, destination_list]) {
        for (NSDictionary *entry in list) {
            NSString *maker = [entry[@"manufacturer"] isKindOfClass:NSString.class] ? entry[@"manufacturer"] : nil;
            [text appendFormat:@"%@ %@: %@%@%@\n", list == source_list ? @"source" : @"destination", entry[@"index"],
                    guest_clean_line(entry[@"name"], 200), maker.length > 0 ? [NSString stringWithFormat:@" (%@)",
                    guest_clean_line(maker, 100)] : @"", [entry[@"offline"] boolValue] ? @" [offline]" : @""];
        }
    }
    if (text.length == 0)
        dprintf(stderr_fd, "%s: no MIDI instruments are connected\n", name);
    return write_text(stdout_fd, text) ? 0 : 1;
}

// --- monitor ---

static int monitor_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {{"json", "-j", false}, {NULL, NULL, false}};
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "", long_options, mapped);
    __block bool json = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "j", ^bool(char option, const char *value) {
        json = true;
        return true;
    }, positional);
    if (count < 0 || count > 1) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int unavailable = ensure_client(stderr_fd, name, false);
    if (unavailable)
        return unavailable;
    NSMutableArray<NSNumber *> *chosen = [NSMutableArray array];
    NSMutableArray<NSNumber *> *indexes = [NSMutableArray array];
    NSArray<NSNumber *> *all = endpoints(true);
    if (count == 1) {
        MIDIEndpointRef source = find_endpoint(positional[0], true, stderr_fd, name);
        if (source == 0)
            return GUEST_EXIT_USAGE;
        [chosen addObject:@(source)];
        [indexes addObject:@([all indexOfObject:@(source)])];
    } else {
        for (NSUInteger i = 0; i < all.count; i++) {
            [chosen addObject:all[i]];
            [indexes addObject:@(i)];
        }
    }
    if (chosen.count == 0) {
        dprintf(stderr_fd, "%s: no MIDI source is connected\n", name);
        return 1;
    }
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    bool outside = false;
    for (NSNumber *source in chosen) {
        [names addObject:endpoint_name((MIDIEndpointRef) source.unsignedIntValue)];
        outside = outside || !is_loopback((MIDIEndpointRef) source.unsignedIntValue);
    }
    if (outside) {
        NSString *detail = [NSString stringWithFormat:@"receive MIDI from %@",
                [names componentsJoinedByString:@", "]];
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_MIDI, "", detail.UTF8String);
        if (denied)
            return denied;
    }
    // As termios location --watch: allowed without asking (always, or a
    // session grant), the monitor ends once that no longer holds; allowed
    // once (the answer at "Ask every time"), once midi is turned off or safe
    // mode is on.
    bool without_asking = outside && guest_policy_allowed_now(GUEST_CAP_MIDI, "");

    // The read block runs on a CoreMIDI thread: it parses into the readers
    // (under their lock) and queues lines; this thread writes them, only as
    // far as the reader takes them without waiting. A program that stops
    // reading its pipe then costs lines (counted, and reported on standard
    // error the same way), never a thread of the app waiting in write.
    GuestPendingOutput *output = [[GuestPendingOutput alloc] initWithLimit:MIDI_QUEUE_MAX];
    GuestPendingOutput *notices = [[GuestPendingOutput alloc] initWithLimit:4];
    NSMutableData *readers = [NSMutableData dataWithLength:chosen.count * sizeof(struct guest_midi_reader)];
    dispatch_semaphore_t arrived = dispatch_semaphore_create(0);
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    MIDIPortRef port = 0;
    void (^deliver)(const MIDIPacketList *, void *) = ^(const MIDIPacketList *list, void *context) {
        NSUInteger slot = (NSUInteger) (uintptr_t) context;
        if (slot >= names.count)
            return;
        double now = CFAbsoluteTimeGetCurrent() - start;
        @synchronized (readers) {
            struct guest_midi_reader *reader = (struct guest_midi_reader *) readers.mutableBytes + slot;
            const MIDIPacket *packet = &list->packet[0];
            for (UInt32 i = 0; i < list->numPackets; i++) {
                guest_midi_read(reader, packet->data, packet->length,
                        ^(const uint8_t *message, size_t length, bool partial) {
                    NSDictionary *fields = guest_midi_describe(message, length);
                    if (json) {
                        NSMutableDictionary *object = [fields mutableCopy];
                        object[@"source"] = indexes[slot];
                        object[@"name"] = names[slot];
                        object[@"time"] = @(round(now * 1000) / 1000);
                        if (partial)
                            object[@"partial"] = @YES;
                        [output add:guest_json_line(object)];
                    } else {
                        [output add:[[NSString stringWithFormat:@"%@\t%@%@\n", indexes[slot],
                                guest_midi_line(fields), partial ? @" partial" : @""]
                                dataUsingEncoding:NSUTF8StringEncoding]];
                    }
                });
                packet = MIDIPacketNext(packet);
            }
        }
        dispatch_semaphore_signal(arrived);
    };
    OSStatus status = MIDIInputPortCreateWithBlock(client, CFSTR("Termios monitor"), &port, deliver);
    if (guest_midi_server_gone(status)) {
        unavailable = ensure_client(stderr_fd, name, true);
        if (unavailable)
            return unavailable;
        // The sources' references may have changed with the server; the
        // same instruments, under the names the prompt showed, or none.
        [chosen removeAllObjects];
        all = endpoints(true);
        for (NSUInteger i = 0; i < indexes.count; i++) {
            NSUInteger index = indexes[i].unsignedIntegerValue;
            if (index < all.count && [endpoint_name((MIDIEndpointRef) all[index].unsignedIntValue)
                    isEqualToString:names[i]])
                [chosen addObject:all[index]];
        }
        if (chosen.count != indexes.count) {
            dprintf(stderr_fd, "%s: the MIDI sources changed; termios midi list shows them\n", name);
            return 1;
        }
        status = MIDIInputPortCreateWithBlock(client, CFSTR("Termios monitor"), &port, deliver);
    }
    if (status != noErr) {
        dprintf(stderr_fd, "%s: cannot open a MIDI input (%d)\n", name, (int) status);
        return 1;
    }
    for (NSUInteger i = 0; i < chosen.count; i++)
        MIDIPortConnectSource(port, (MIDIEndpointRef) chosen[i].unsignedIntValue, (void *) (uintptr_t) i);
    // Until Ctrl-C (or another signal), or until the reader of a pipe is gone.
    int result = 0;
    unsigned long reported = 0;
    for (;;) {
        guest_wait(arrived, 0.25);
        if (![output flushNow:stdout_fd])
            break;
        unsigned long lost = output.dropped;
        if (lost > reported) {
            [notices add:[[NSString stringWithFormat:@"%s: %lu messages dropped: the output is read too slowly\n",
                    name, lost - reported] dataUsingEncoding:NSUTF8StringEncoding]];
            reported = lost;
        }
        [notices flushNow:stderr_fd];
        if (guest_cancelled())
            break;
        if (guest_stdout_reader_gone()) {
            result = 128 + SIGPIPE;
            break;
        }
        if (outside && !guest_policy_still_allowed(GUEST_CAP_MIDI, without_asking)) {
            dprintf(stderr_fd, "%s: the permission to receive MIDI has ended\n", name);
            result = GUEST_EXIT_DENIED;
            break;
        }
    }
    MIDIPortDispose(port);
    return result;
}

// --- send ---

// *sent: the bytes sent before an error.
static OSStatus send_bytes(MIDIPortRef port, MIDIEndpointRef destination, const uint8_t *bytes, size_t length,
        size_t *sent) {
    // One packet per message, each list sized for its message.
    size_t i = 0;
    *sent = 0;
    while (i < length) {
        int need = guest_midi_message_length(bytes[i]);
        size_t size = need > 0 ? (size_t) need : 0;
        if (need == 0) {
            while (i + size < length && bytes[i + size] != 0xf7)
                size++;
            size++;
        }
        size_t buffer_size = sizeof(MIDIPacketList) + sizeof(MIDIPacket) + size;
        MIDIPacketList *list = malloc(buffer_size);
        if (list == NULL)
            return -1;
        MIDIPacket *packet = MIDIPacketListInit(list);
        packet = MIDIPacketListAdd(list, buffer_size, packet, 0, size, bytes + i);
        OSStatus status = packet == NULL ? -1 : MIDISend(port, destination, list);
        free(list);
        if (status != noErr)
            return status;
        i += size;
        *sent = i;
    }
    return noErr;
}

// Sends through the app's port. When the server was lost, makes the client
// and port again (once per command: *rebuilt), finds the destination again
// by spec, since its reference may have changed, and sends the rest, only
// to a destination of the name found first (chosen): an index may name
// another instrument once the list has changed.
static bool send_retrying(MIDIEndpointRef *destination, const char *spec, NSString *chosen, const uint8_t *bytes,
        size_t length, bool *rebuilt, int stderr_fd, const char *name) {
    size_t sent = 0;
    OSStatus status = send_bytes(output_port, *destination, bytes, length, &sent);
    if (status == noErr)
        return true;
    if (*rebuilt || !guest_midi_server_gone(status))
        return false;
    *rebuilt = true;
    if (ensure_client(stderr_fd, name, true) != 0)
        return false;
    MIDIEndpointRef again = find_endpoint(spec, false, stderr_fd, name);
    if (again == 0)
        return false;
    if (![endpoint_name(again) isEqualToString:chosen]) {
        dprintf(stderr_fd, "%s: the MIDI destinations changed while sending; %s is now another one\n", name, spec);
        return false;
    }
    *destination = again;
    size_t rest = 0;
    return send_bytes(output_port, again, bytes + sent, length - sent, &rest) == noErr;
}

static bool parse_number(const char *text, long low, long high, long *value) {
    char *end = NULL;
    long result = strtol(text, &end, 10);
    if (end == text || *end != '\0' || result < low || result > high)
        return false;
    *value = result;
    return true;
}

static int send_main(int argc, char **argv, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"note", "-n", true}, {"velocity", "-v", true}, {"channel", "-c", true}, {"ms", "-m", true},
        {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "n:v:c:m:", long_options, mapped);
    __block long note = -1, velocity = 100, channel = 1, ms = MIDI_NOTE_DEFAULT_MS;
    __block bool note_options = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "n:v:c:m:", ^bool(char option, const char *value) {
        switch (option) {
            case 'n': return parse_number(value, 0, 127, &note);
            case 'v': note_options = true; return parse_number(value, 0, 127, &velocity);
            case 'c': note_options = true; return parse_number(value, 1, 16, &channel);
            case 'm': note_options = true; return parse_number(value, 1, MIDI_NOTE_MAX_MS, &ms);
        }
        return false;
    }, positional);
    bool play_note = note >= 0;
    if (count < 1 || (play_note && count != 1) || (!play_note && (count < 2 || note_options))) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    uint8_t *bytes = malloc(GUEST_MIDI_SEND_MAX);
    if (bytes == NULL)
        return 1;
    int length;
    if (play_note) {
        length = 3;
        bytes[0] = (uint8_t) (0x90 | (channel - 1));
        bytes[1] = (uint8_t) note;
        bytes[2] = (uint8_t) velocity;
    } else {
        length = guest_midi_parse_hex(count - 1, positional + 1, bytes, GUEST_MIDI_SEND_MAX);
        const char *problem = NULL;
        if (length < 0 || !guest_midi_validate(bytes, (size_t) length, &problem)) {
            dprintf(stderr_fd, "%s: %s\n", name, length < 0 ? "give whole hex bytes, such as 90 3c 64, at most 32768" :
                    problem);
            free(bytes);
            return GUEST_EXIT_USAGE;
        }
    }
    int unavailable = ensure_client(stderr_fd, name, false);
    if (unavailable) {
        free(bytes);
        return unavailable;
    }
    MIDIEndpointRef destination = find_endpoint(positional[0], false, stderr_fd, name);
    if (destination == 0) {
        free(bytes);
        return GUEST_EXIT_USAGE;
    }
    if (!is_loopback(destination)) {
        NSString *detail = play_note ?
                [NSString stringWithFormat:@"play note %ld on channel %ld of %@ for %ld ms", note, channel,
                        endpoint_name(destination), ms] :
                [NSString stringWithFormat:@"send %d bytes of MIDI to %@", length, endpoint_name(destination)];
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_MIDI, "", detail.UTF8String);
        if (denied) {
            free(bytes);
            return denied;
        }
    }
    bool rebuilt = false;
    NSString *chosen = endpoint_name(destination);
    bool sent = send_retrying(&destination, positional[0], chosen, bytes, (size_t) length, &rebuilt, stderr_fd, name);
    if (sent && play_note) {
        // The note ends after the time given, or at once when the command is
        // cancelled, so no note is left sounding.
        dispatch_semaphore_t never = dispatch_semaphore_create(0);
        guest_wait(never, (double) ms / 1000);
        const uint8_t off[] = {(uint8_t) (0x80 | (channel - 1)), (uint8_t) note, 0};
        sent = send_retrying(&destination, positional[0], chosen, off, sizeof(off), &rebuilt, stderr_fd, name);
    }
    free(bytes);
    if (!sent) {
        dprintf(stderr_fd, "%s: CoreMIDI did not send the message\n", name);
        return 1;
    }
    return 0;
}

// --- loopback (self-test launches only) ---

#ifndef MIDI_LOOPBACK
static int loopback_main(int stdout_fd, int stderr_fd, const char *name) {
    (void) stdout_fd;
    dprintf(stderr_fd, "%s: the loopback exists only in a self-test launch\n", name);
    return GUEST_EXIT_DENIED;
}
#else
static int loopback_main(int stdout_fd, int stderr_fd, const char *name) {
    if (![NSProcessInfo.processInfo.arguments containsObject:MIDI_SELF_TEST_ARGUMENT]) {
        dprintf(stderr_fd, "%s: the loopback exists only in a self-test launch\n", name);
        return GUEST_EXIT_DENIED;
    }
    int unavailable = ensure_client(stderr_fd, name, false);
    if (unavailable)
        return unavailable;
    __block OSStatus status = noErr;
    __block bool made = false;
    unavailable = run_setup(stderr_fd, name, ^{
        if (loopback_source == 0)
            status = MIDISourceCreate(client, CFSTR("Termios Loopback"), &loopback_source);
        if (status == noErr && loopback_destination == 0) {
            MIDIEndpointRef source = loopback_source;
            status = MIDIDestinationCreateWithBlock(client, CFSTR("Termios Loopback"), &loopback_destination,
                    ^(const MIDIPacketList *list, void *context) {
                MIDIReceived(source, list);
            });
        }
        made = loopback_source != 0 && loopback_destination != 0;
    });
    if (unavailable)
        return unavailable;
    if (status != noErr || !made) {
        dprintf(stderr_fd, "%s: cannot create the loopback (%d)\n", name, (int) status);
        return 1;
    }
    NSUInteger source = [endpoints(true) indexOfObject:@(loopback_source)];
    NSUInteger destination = [endpoints(false) indexOfObject:@(loopback_destination)];
    guest_print_json(stdout_fd, @{@"name": @"Termios Loopback",
            @"source": source == NSNotFound ? [NSNull null] : @(source),
            @"destination": destination == NSNotFound ? [NSNull null] : @(destination)});
    return 0;
}
#endif

int guest_midi_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        usage(stdout_fd, name);
        dprintf(stdout_fd, "Lists MIDI sources and destinations, prints the messages a source sends (one per\n"
                "line, until interrupted), or sends raw bytes or one note. SOURCE and DESTINATION are\n"
                "an index or a name from list. Channels are 1 to 16; --ms (default %d) holds the note.\n",
                MIDI_NOTE_DEFAULT_MS);
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "";
    @autoreleasepool {
        if (strcmp(action, "list") == 0)
            return list_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "monitor") == 0)
            return monitor_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "send") == 0)
            return send_main(argc - 1, argv + 1, stderr_fd, name);
        if (strcmp(action, "loopback") == 0 && argc == 2)
            return loopback_main(stdout_fd, stderr_fd, name);
    }
    usage(stderr_fd, name);
    return GUEST_EXIT_USAGE;
}

#endif
