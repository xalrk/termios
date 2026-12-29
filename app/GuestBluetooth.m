// termios ble: the phone as a Bluetooth LE central for guest programs,
// through CoreBluetooth. It finds nearby devices, lists a device's services,
// reads and writes characteristics, follows notifications and exchanges bytes
// with a serial-style device (the Nordic UART Service by default). Every
// action asks for the bluetooth capability (off by default;
// docs/GUEST_POLICY.md) once its arguments are read, and the central manager
// is made only after that, so iOS asks for Bluetooth access only for a
// command the user allowed.
//
// A connection lives as long as the command that made it: everything is let
// go when the command ends, is interrupted or killed (a guest signal cancels
// it), when Termios goes to the background, when the bluetooth permission no
// longer allows it, or when the reader of its output is gone. There is no
// background mode and no state restoration.
// CoreBluetooth is called, and calls back, on one serial queue only; the
// guest thread waits for it and alone writes to the guest's descriptors, so
// a callback that comes after the command ended finds nothing to write to.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#include "BleQuestion.h"

_Static_assert(CBCharacteristicPropertyBroadcast == 0x01 && CBCharacteristicPropertyRead == 0x02 &&
        CBCharacteristicPropertyWriteWithoutResponse == 0x04 && CBCharacteristicPropertyWrite == 0x08 &&
        CBCharacteristicPropertyNotify == 0x10 && CBCharacteristicPropertyIndicate == 0x20 &&
        CBCharacteristicPropertyAuthenticatedSignedWrites == 0x40 &&
        CBCharacteristicPropertyExtendedProperties == 0x80, "guest_ble_properties reads these bits");

// The Nordic UART Service: the device reads what is written to RX and
// notifies what it sends on TX.
static const char *const UART_SERVICE = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E";
static const char *const UART_RX = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E";
static const char *const UART_TX = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E";
// How long the first use waits for the answer to iOS's own Bluetooth prompt.
#define BLE_PROMPT_WAIT 120
// How often a waiting command looks at its state, in seconds.
#define BLE_TICK 0.25
#define UART_TICK 0.05

static void usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s scan [-d SECONDS] [--service UUID]... [--json]\n"
            "       %s info DEVICE [--json] [-T SECONDS]\n"
            "       %s read DEVICE CHARACTERISTIC [--service UUID] [--raw] [-T SECONDS]\n"
            "       %s write DEVICE CHARACTERISTIC [--service UUID] [--no-response] [-T SECONDS]\n"
            "             (--hex HEX | --text TEXT | -)\n"
            "       %s notify DEVICE CHARACTERISTIC [--service UUID] [-d SECONDS] [--count N] [--raw]\n"
            "             [-T SECONDS]\n"
            "       %s uart DEVICE [--service UUID --rx UUID --tx UUID] [-d SECONDS] [-T SECONDS]\n",
            name, name, name, name, name, name);
}

static dispatch_queue_t ble_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("termios.ble", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

// Runs block on the Bluetooth queue and waits for it. Nothing on that queue
// waits for a guest thread, so this returns at once. Guest threads only.
static void on_ble(void (^block)(void)) {
    dispatch_sync(ble_queue(), block);
}

static NSString *uuid_text(CBUUID *uuid) {
    NSData *data = uuid.data;
    uint8_t canonical[16];
    size_t length = guest_ble_canonical_uuid(data.bytes, data.length, canonical);
    return guest_ble_uuid_text(canonical, length) ?: @"?";
}

static CBUUID *uuid_object(const uint8_t *bytes, size_t length) {
    return [CBUUID UUIDWithData:[NSData dataWithBytes:bytes length:length]];
}

static NSString *failure_text(NSError *error) {
    return guest_clean_line(error.localizedDescription ?: @"unknown error", 200);
}

// Waits for the reader as a blocking write does, until the command is
// cancelled.
static bool write_all(int fd, NSData *data) {
    return guest_write_cancellable(fd, data.bytes, data.length, ^bool { return guest_cancelled(); });
}

// --- Names for the permission question ---
//
// The name each device gave itself when it was last seen, since Termios
// started: a program can give a bare identifier, which tells the user
// nothing. Only on the Bluetooth queue.

#define BLE_NAMES_MAX 512
static NSMutableDictionary<NSUUID *, NSString *> *ble_names;
static NSMutableOrderedSet<NSUUID *> *ble_named; // the one named last at the end

// name as the device gave it: the question cleans and cuts it.
static void note_name(NSUUID *identifier, NSString *name) {
    if (identifier == nil || ![name isKindOfClass:NSString.class] || name.length == 0 ||
            [name lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > GUEST_BLE_NAME_BYTES_MAX)
        return;
    if ([ble_names[identifier] isEqualToString:name])
        return;
    if (ble_names == nil) {
        ble_names = [NSMutableDictionary dictionary];
        ble_named = [NSMutableOrderedSet orderedSet];
    }
    [ble_named removeObject:identifier];
    [ble_named addObject:identifier];
    ble_names[identifier] = [name copy];
    if (ble_named.count > BLE_NAMES_MAX) {
        [ble_names removeObjectForKey:ble_named.firstObject];
        [ble_named removeObjectAtIndex:0];
    }
}

// Guest threads.
static NSString *last_name(NSUUID *identifier) {
    __block NSString *name = nil;
    on_ble(^{
        name = identifier != nil ? ble_names[identifier] : nil;
    });
    return name;
}

// --- One command's state, kept on the Bluetooth queue ---

@interface TermiosBleSession : NSObject <CBPeripheralDelegate>
// Signalled on every event; the guest thread waits on it.
@property (readonly) dispatch_semaphore_t signal;
// Guest thread only: whether the command was allowed without asking (see
// guest_policy_still_allowed).
@property BOOL withoutAsking;
// Only on the Bluetooth queue from here on.
@property BOOL ended;
@property NSUUID *device;              // the device this command holds
@property CBPeripheral *peripheral;
@property BOOL connecting, connected, disconnected, failed;
@property NSString *failure;
// What a scan saw, by identifier: peripheral, name (cleaned), raw (the name
// as advertised, for name:TEXT), rssi, services, connectable.
@property NSMutableDictionary<NSUUID *, NSMutableDictionary *> *seen;
@property BOOL seenFull;
@property BOOL servicesDone;
@property NSInteger characteristicsPending;
// read: the value read; notify and uart: following, and the values go to
// output (hex lines, or raw bytes) as they come, at most limit of them.
@property CBCharacteristic *watched;
@property BOOL following, subscribed, notifyDone, raw;
@property BOOL valueArrived;
@property NSData *value;
@property GuestPendingOutput *output;
@property unsigned long received, limit;
@property BOOL writing, writeDone;
@property CFAbsoluteTime writeStarted;
- (void)poke;
// Whether the session holds peripheral and has not ended.
- (BOOL)owns:(CBPeripheral *)peripheral;
- (void)seePeripheral:(CBPeripheral *)peripheral advertisement:(NSDictionary *)advertisement rssi:(NSNumber *)rssi;
@end

@implementation TermiosBleSession

- (instancetype)init {
    if ((self = [super init])) {
        _signal = dispatch_semaphore_create(0);
        _seen = [NSMutableDictionary dictionary];
    }
    return self;
}

- (void)poke {
    dispatch_semaphore_signal(_signal);
}

- (BOOL)owns:(CBPeripheral *)peripheral {
    return !self.ended && self.peripheral != nil && peripheral == self.peripheral;
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    if (![self owns:peripheral])
        return;
    if (error != nil)
        self.failure = failure_text(error);
    self.servicesDone = YES;
    [self poke];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service
        error:(NSError *)error {
    if (![self owns:peripheral])
        return;
    if (error != nil && self.failure == nil)
        self.failure = failure_text(error);
    self.characteristicsPending--;
    [self poke];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
        error:(NSError *)error {
    if (![self owns:peripheral] || characteristic != self.watched)
        return;
    if (self.following) {
        if (error != nil || !self.subscribed || (self.limit > 0 && self.received >= self.limit))
            return;
        self.received++;
        NSData *value = characteristic.value ?: [NSData data];
        if (!self.raw)
            value = [[guest_ble_hex(value) stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
        // Bounded: a device that floods costs the oldest values, never memory.
        [self.output add:value];
    } else {
        self.value = characteristic.value ?: [NSData data];
        if (error != nil)
            self.failure = failure_text(error);
        self.valueArrived = YES;
    }
    [self poke];
}

- (void)peripheral:(CBPeripheral *)peripheral didWriteValueForCharacteristic:(CBCharacteristic *)characteristic
        error:(NSError *)error {
    if (![self owns:peripheral])
        return;
    if (error != nil && self.failure == nil)
        self.failure = failure_text(error);
    self.writing = NO;
    self.writeDone = YES;
    [self poke];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)characteristic
        error:(NSError *)error {
    if (![self owns:peripheral] || characteristic != self.watched)
        return;
    if (error != nil)
        self.failure = failure_text(error);
    self.notifyDone = YES;
    [self poke];
}

- (void)peripheralIsReadyToSendWriteWithoutResponse:(CBPeripheral *)peripheral {
    if ([self owns:peripheral])
        [self poke];
}

- (void)seePeripheral:(CBPeripheral *)peripheral advertisement:(NSDictionary *)advertisement rssi:(NSNumber *)rssi {
    NSUUID *identifier = peripheral.identifier;
    if (identifier == nil)
        return;
    NSMutableDictionary *entry = self.seen[identifier];
    if (entry == nil) {
        if (self.seen.count >= GUEST_BLE_DEVICES_MAX) {
            self.seenFull = YES;
            return;
        }
        entry = [@{@"peripheral": peripheral, @"rssi": @127, @"connectable": @(-1),
                @"services": [NSMutableOrderedSet orderedSet]} mutableCopy];
        self.seen[identifier] = entry;
        // Only a new device can end a wait (name:TEXT, or an identifier
        // looked for by a scan): later advertisements wake nobody.
        [self poke];
    }
    // Names and services come from the device: cleaned and bounded here.
    // name:TEXT is matched against the name as advertised, so that a name
    // that only looks the same once cleaned is not a match.
    id name = advertisement[CBAdvertisementDataLocalNameKey];
    // Cleaned again only when it changed.
    NSString *raw = [name isKindOfClass:NSString.class] ? name : peripheral.name;
    note_name(identifier, raw);
    if ([raw isKindOfClass:NSString.class] && ![raw isEqualToString:entry[@"raw"]]) {
        if ([raw lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= GUEST_BLE_NAME_BYTES_MAX)
            entry[@"raw"] = [raw copy];
        NSString *clean = guest_ble_name(raw);
        if (clean != nil)
            entry[@"name"] = clean;
    }
    if ([rssi isKindOfClass:NSNumber.class] && rssi.longValue != 127)
        entry[@"rssi"] = @(rssi.longValue);
    id connectable = advertisement[CBAdvertisementDataIsConnectable];
    if ([connectable isKindOfClass:NSNumber.class])
        entry[@"connectable"] = @([connectable boolValue] ? 1 : 0);
    NSMutableOrderedSet *services = entry[@"services"];
    id advertised = advertisement[CBAdvertisementDataServiceUUIDsKey];
    if ([advertised isKindOfClass:NSArray.class]) {
        for (id uuid in advertised) {
            if (services.count >= GUEST_BLE_ADVERTISED_MAX)
                break;
            if ([uuid isKindOfClass:CBUUID.class])
                [services addObject:uuid_text(uuid)];
        }
    }
}

@end

// --- The app's one central manager, made on first allowed use ---

@interface TermiosBleHub : NSObject <CBCentralManagerDelegate>
// Only on the Bluetooth queue.
@property CBCentralManager *central;
@property NSMutableSet<TermiosBleSession *> *sessions;
@property TermiosBleSession *scanner;    // one scan at a time
@property NSMutableSet<NSUUID *> *devices; // in use, one command each
// Devices whose connection an ended command cancelled, until the end of that
// connection is reported: that report belongs to no running command.
@property NSMutableSet<NSUUID *> *closing;
@end

static TermiosBleHub *hub; // made and used on the Bluetooth queue

@implementation TermiosBleHub

- (instancetype)init {
    if ((self = [super init])) {
        _sessions = [NSMutableSet set];
        _devices = [NSMutableSet set];
        _closing = [NSMutableSet set];
    }
    return self;
}

- (void)pokeAll {
    for (TermiosBleSession *session in self.sessions)
        [session poke];
}

- (TermiosBleSession *)sessionFor:(CBPeripheral *)peripheral {
    for (TermiosBleSession *session in self.sessions) {
        if ([session owns:peripheral])
            return session;
    }
    return nil;
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    [self pokeAll];
}

- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
        advertisementData:(NSDictionary<NSString *, id> *)advertisementData RSSI:(NSNumber *)RSSI {
    TermiosBleSession *scanner = self.scanner;
    if (scanner != nil && !scanner.ended)
        [scanner seePeripheral:peripheral advertisement:advertisementData rssi:RSSI];
}

// The end of a connection an ended command cancelled: taken here, so it is
// never counted against the next command on that device.
- (BOOL)closed:(CBPeripheral *)peripheral {
    NSUUID *identifier = peripheral.identifier;
    if (identifier == nil || ![self.closing containsObject:identifier])
        return NO;
    [self.closing removeObject:identifier];
    [self pokeAll];
    return YES;
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral {
    // Reports come in order: the old connection's end, if it was reported
    // at all, came before this.
    if (peripheral.identifier != nil)
        [self.closing removeObject:peripheral.identifier];
    note_name(peripheral.identifier, peripheral.name);
    TermiosBleSession *session = [self sessionFor:peripheral];
    session.connected = YES;
    [session poke];
}

- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peripheral
        error:(NSError *)error {
    if ([self closed:peripheral])
        return;
    TermiosBleSession *session = [self sessionFor:peripheral];
    session.failed = YES;
    session.failure = failure_text(error);
    [session poke];
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral
        error:(NSError *)error {
    if ([self closed:peripheral])
        return;
    TermiosBleSession *session = [self sessionFor:peripheral];
    // Only a connection this command made can be lost.
    if (session.connected)
        session.disconnected = YES;
    [session poke];
}

@end

// Whether Termios is in the background. Any thread.
static _Atomic bool in_background;

// Guest thread, before a command checks that Termios is in front: watches
// for moves to the background from now on, with two observers registered on
// the main thread the first time, and reads the state there. Both
// notifications are posted on the main thread, so a move after this is seen
// by the observers and one before it by the state. False when the main
// thread did not answer in time.
static bool watch_background(void) {
    return guest_on_main(3, ^{
        static BOOL watching;
        if (!watching) {
            watching = YES;
            NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
            [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil
                    usingBlock:^(NSNotification *notification) {
                in_background = true;
                dispatch_async(ble_queue(), ^{
                    [hub pokeAll];
                });
            }];
            [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil
                    usingBlock:^(NSNotification *notification) {
                in_background = false;
            }];
        }
        in_background = UIApplication.sharedApplication.applicationState == UIApplicationStateBackground;
    });
}

// --- Waiting ---

enum ble_end { BLE_DONE, BLE_TIMEOUT, BLE_CANCELLED, BLE_BACKGROUND, BLE_OFF, BLE_DISCONNECTED, BLE_WITHDRAWN };

// Waits up to seconds for done, which is asked on the Bluetooth queue. Ends
// sooner when the command is cancelled, when Termios goes to the
// background, when the permission no longer allows the command, when
// Bluetooth stops being on (with watch_power), or when the session's device
// disconnects.
static enum ble_end wait_for(TermiosBleSession *session, double seconds, bool watch_power, BOOL (^done)(void)) {
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    for (;;) {
        __block BOOL finished = NO, lost = NO, off = NO;
        on_ble(^{
            finished = done();
            lost = session.connected && session.disconnected;
            off = watch_power && hub.central.state != CBManagerStatePoweredOn;
        });
        if (finished)
            return BLE_DONE;
        if (lost)
            return BLE_DISCONNECTED;
        if (off)
            return BLE_OFF;
        if (in_background)
            return BLE_BACKGROUND;
        if (guest_cancelled())
            return BLE_CANCELLED;
        // As termios location --watch: turning the permission off or safe
        // mode on ends every command, a lowered level or an ended session
        // grant the commands it no longer allows without asking.
        if (!guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, session.withoutAsking))
            return BLE_WITHDRAWN;
        double left = seconds - (CFAbsoluteTimeGetCurrent() - start);
        if (left <= 0)
            return BLE_TIMEOUT;
        guest_wait(session.signal, MIN(left, BLE_TICK));
    }
}

// The exit status for how a wait ended, after a message; what says what did
// not happen in time.
static int ended_status(enum ble_end end, int stderr_fd, const char *name, const char *what, double seconds) {
    switch (end) {
        case BLE_DONE:
            return 0;
        case BLE_TIMEOUT:
            guest_printf(stderr_fd, "%s: %s within %g s\n", name, what, seconds);
            return GUEST_EXIT_TIMEOUT;
        case BLE_CANCELLED:
            return 1;
        case BLE_BACKGROUND:
            guest_printf(stderr_fd, "%s: Termios went to the background; Bluetooth commands run only in front\n", name);
            return GUEST_EXIT_BACKGROUND;
        case BLE_OFF:
            guest_printf(stderr_fd, "%s: Bluetooth was turned off\n", name);
            return GUEST_BLE_EXIT_UNAVAILABLE;
        case BLE_DISCONNECTED:
            guest_printf(stderr_fd, "%s: the device disconnected\n", name);
            return GUEST_BLE_EXIT_NOT_FOUND;
        case BLE_WITHDRAWN:
            guest_printf(stderr_fd, "%s: the permission to use Bluetooth has ended\n", name);
            return GUEST_EXIT_DENIED;
    }
    return 1;
}

// --- Starting and ending a command ---

// Asks for the bluetooth capability, then for Termios in the foreground.
// rows: what the question says, as ble_question_rows writes it.
static int allow(int stderr_fd, const char *name, const char *rows) {
    int denied = guest_policy_check_rows(stderr_fd, name, GUEST_CAP_BLUETOOTH, "", rows);
    if (denied)
        return denied;
    if (!watch_background() || !guest_foreground(3)) {
        guest_printf(stderr_fd, "%s: Termios is not in the foreground; Bluetooth commands run only in front\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    return 0;
}

// Right after allow.
static TermiosBleSession *start_session(void) {
    TermiosBleSession *session = [TermiosBleSession new];
    session.withoutAsking = guest_policy_allowed_now(GUEST_CAP_BLUETOOTH, "");
    on_ble(^{
        if (hub == nil)
            hub = [TermiosBleHub new];
        [hub.sessions addObject:session];
    });
    return session;
}

// Lets go of everything the command holds: its scan, its subscription, its
// connection and its device. Callbacks after this find nothing to do.
static void end_session(TermiosBleSession *session) {
    on_ble(^{
        session.ended = YES;
        if (hub.scanner == session) {
            [hub.central stopScan];
            hub.scanner = nil;
        }
        CBPeripheral *peripheral = session.peripheral;
        if (peripheral != nil) {
            if (session.subscribed && session.watched != nil && peripheral.state == CBPeripheralStateConnected)
                [peripheral setNotifyValue:NO forCharacteristic:session.watched];
            if (peripheral.delegate == session)
                peripheral.delegate = nil;
            if (session.connecting && peripheral.state != CBPeripheralStateDisconnected) {
                [hub.central cancelPeripheralConnection:peripheral];
                if (peripheral.identifier != nil)
                    [hub.closing addObject:peripheral.identifier];
            }
        }
        if (session.device != nil)
            [hub.devices removeObject:session.device];
        session.device = nil;
        session.peripheral = nil;
        session.watched = nil;
        [session.seen removeAllObjects];
        [hub.sessions removeObject:session];
    });
}

// Makes the central manager on first use and waits until Bluetooth says
// whether it is on. 0 when it is; otherwise the status, after a message
// that says what to change. Never opens Settings.
static int bluetooth_ready(TermiosBleSession *session, int stderr_fd, const char *name) {
    if (TARGET_OS_SIMULATOR) {
        guest_printf(stderr_fd, "%s: the simulator has no Bluetooth\n", name);
        return GUEST_BLE_EXIT_UNAVAILABLE;
    }
    CBManagerAuthorization authorization = CBManager.authorization;
    if (authorization == CBManagerAuthorizationDenied || authorization == CBManagerAuthorizationRestricted) {
        guest_printf(stderr_fd, "%s: Bluetooth is not allowed for Termios; allow it in Settings > Termios\n", name);
        return GUEST_BLE_EXIT_UNAVAILABLE;
    }
    on_ble(^{
        // No alert of iOS's own when Bluetooth is off: the command says so.
        if (hub.central == nil)
            hub.central = [[CBCentralManager alloc] initWithDelegate:hub queue:ble_queue()
                    options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
    });
    // The first use shows iOS's prompt; the state is unknown until it is
    // answered.
    double seconds = authorization == CBManagerAuthorizationNotDetermined ? BLE_PROMPT_WAIT : 10;
    enum ble_end end = wait_for(session, seconds, false, ^BOOL {
        CBManagerState state = hub.central.state;
        return state != CBManagerStateUnknown && state != CBManagerStateResetting;
    });
    if (end != BLE_DONE && end != BLE_TIMEOUT)
        return ended_status(end, stderr_fd, name, "", 0);
    __block CBManagerState state = CBManagerStateUnknown;
    on_ble(^{
        state = hub.central.state;
    });
    switch (state) {
        case CBManagerStatePoweredOn:
            return 0;
        case CBManagerStatePoweredOff:
            guest_printf(stderr_fd, "%s: Bluetooth is off; turn it on in Control Center or Settings\n", name);
            break;
        case CBManagerStateUnauthorized:
            guest_printf(stderr_fd, "%s: Bluetooth is not allowed for Termios; allow it in Settings > Termios\n", name);
            break;
        case CBManagerStateUnsupported:
            guest_printf(stderr_fd, "%s: this device has no Bluetooth LE\n", name);
            break;
        default:
            guest_printf(stderr_fd, "%s: Bluetooth did not become ready; try again\n", name);
            break;
    }
    return GUEST_BLE_EXIT_UNAVAILABLE;
}

// Starts a scan for session; false while another command scans.
static bool start_scan(TermiosBleSession *session, NSArray<CBUUID *> *services) {
    __block bool started = false;
    on_ble(^{
        if (hub.scanner != nil)
            return;
        hub.scanner = session;
        [hub.central scanForPeripheralsWithServices:services.count > 0 ? services : nil
                options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @YES}];
        started = true;
    });
    return started;
}

static void stop_scan(TermiosBleSession *session) {
    on_ble(^{
        if (hub.scanner == session) {
            [hub.central stopScan];
            hub.scanner = nil;
        }
    });
}

static int scan_busy(int stderr_fd, const char *name) {
    guest_printf(stderr_fd, "%s: another termios ble command is scanning; try again when it ends\n", name);
    return GUEST_EXIT_BUSY;
}

// --- Arguments ---

// DEVICE: an identifier from termios ble scan, or name:TEXT.
struct ble_device_spec {
    bool by_name;
    uint8_t identifier[16];
    const char *text;
};

static bool parse_device(const char *text, struct ble_device_spec *spec) {
    spec->text = text;
    spec->by_name = strncmp(text, "name:", 5) == 0;
    if (spec->by_name) {
        spec->text = text + 5;
        return spec->text[0] != '\0' && strlen(spec->text) <= GUEST_BLE_NAME_BYTES_MAX;
    }
    return guest_ble_parse_identifier(text, spec->identifier);
}

struct ble_uuid {
    uint8_t bytes[16];
    size_t length; // 0: not given
};

static bool parse_uuid(const char *text, struct ble_uuid *uuid) {
    uuid->length = guest_ble_parse_uuid(text, uuid->bytes);
    return uuid->length > 0;
}

static NSString *ble_uuid_text(const struct ble_uuid *uuid) {
    return uuid->length > 0 ? guest_ble_uuid_text(uuid->bytes, uuid->length) : nil;
}

static bool parse_seconds(const char *text, double maximum, double *seconds) {
    return guest_parse_timeout(text, seconds) && *seconds <= maximum;
}

// The name iOS remembers for a device not seen since Termios started. Only
// when an allowed command has turned Bluetooth on in the app already: the
// question neither starts it nor waits for it.
static NSString *remembered_name(NSUUID *identifier) {
    __block NSString *name = nil;
    on_ble(^{
        if (identifier == nil || hub.central.state != CBManagerStatePoweredOn)
            return;
        note_name(identifier, [hub.central retrievePeripheralsWithIdentifiers:@[identifier]].firstObject.name);
        name = ble_names[identifier];
    });
    return name;
}

// Asks for a command on one device: action is what it does, data what a write
// sends (nil otherwise). The device is named by its identifier and by the
// name it gave itself when it was last seen, or by the name looked for.
static int allow_device(int stderr_fd, const char *name, NSString *action, NSData *data,
        const struct ble_device_spec *spec) {
    NSUUID *identifier = spec->by_name ? nil : [[NSUUID alloc] initWithUUIDBytes:spec->identifier];
    NSString *known = spec->by_name ? guest_string(spec->text) : last_name(identifier) ?: remembered_name(identifier);
    char rows[BLE_QUESTION_SIZE];
    _Static_assert(sizeof(GUEST_POLICY_ROW) == sizeof(BLE_QUESTION_ROW) &&
            GUEST_POLICY_ROW[0] == BLE_QUESTION_ROW[0], "rows are separated as GuestPolicy.h says");
    ble_question_rows(rows, action.UTF8String, data.bytes, data.length, spec->by_name ? NULL : spec->text,
            known.UTF8String);
    return allow(stderr_fd, name, rows);
}

// --- Reaching a device ---

// The peripheral DEVICE names: one iOS knows by that identifier, or else the
// one a short scan finds by identifier or by name.
static int find_device(TermiosBleSession *session, const struct ble_device_spec *spec, int stderr_fd,
        const char *name, CBPeripheral **found) {
    NSUUID *wanted = spec->by_name ? nil : [[NSUUID alloc] initWithUUIDBytes:spec->identifier];
    __block CBPeripheral *peripheral = nil;
    if (wanted != nil) {
        on_ble(^{
            peripheral = [hub.central retrievePeripheralsWithIdentifiers:@[wanted]].firstObject;
        });
    }
    if (peripheral == nil) {
        if (!start_scan(session, nil))
            return scan_busy(stderr_fd, name);
        // A name is looked for during the whole scan, so two devices of the
        // same name are both seen.
        enum ble_end end = wait_for(session, GUEST_BLE_NAME_SCAN, true, ^BOOL {
            return wanted != nil && session.seen[wanted] != nil;
        });
        stop_scan(session);
        if (end != BLE_DONE && end != BLE_TIMEOUT)
            return ended_status(end, stderr_fd, name, "", 0);
        const char *text = spec->text;
        NSMutableArray<CBPeripheral *> *matches = [NSMutableArray array];
        __block BOOL full = NO;
        on_ble(^{
            for (NSUUID *key in session.seen) {
                NSDictionary *entry = session.seen[key];
                if (wanted != nil ? [key isEqual:wanted] : guest_ble_name_matches(entry[@"raw"], text))
                    [matches addObject:entry[@"peripheral"]];
            }
            full = session.seenFull;
            [session.seen removeAllObjects];
        });
        // Devices past the limit were not looked at: one match could be one
        // of several.
        if (spec->by_name && full) {
            guest_printf(stderr_fd, "%s: more than %d devices are nearby, too many to choose one by name; give the "
                    "identifier from termios ble scan\n", name, GUEST_BLE_DEVICES_MAX);
            return GUEST_EXIT_USAGE;
        }
        if (matches.count > 1) {
            guest_printf(stderr_fd, "%s: several devices nearby are named %s; give the identifier from termios ble scan\n",
                    name, spec->text);
            return GUEST_EXIT_USAGE;
        }
        if (matches.count == 0) {
            guest_printf(stderr_fd, spec->by_name ? "%s: no device named %s is nearby\n" :
                    "%s: device %s is not nearby; termios ble scan lists the devices in range\n", name, spec->text);
            return GUEST_BLE_EXIT_NOT_FOUND;
        }
        peripheral = matches[0];
    }
    *found = peripheral;
    return 0;
}

// Connects to the device; at most GUEST_BLE_CONNECTIONS_MAX at a time and one
// command per device. A connection the previous command on the device
// cancelled is let close first; all of it within timeout.
static int connect_device(TermiosBleSession *session, CBPeripheral *peripheral, double timeout, int stderr_fd,
        const char *name) {
    __block int refused = 0;
    on_ble(^{
        if ([hub.devices containsObject:peripheral.identifier]) {
            refused = 1;
        } else if (hub.devices.count >= GUEST_BLE_CONNECTIONS_MAX) {
            refused = 2;
        } else {
            [hub.devices addObject:peripheral.identifier];
            session.device = peripheral.identifier;
        }
    });
    if (refused == 1)
        guest_printf(stderr_fd, "%s: another termios ble command is using this device\n", name);
    if (refused == 2)
        guest_printf(stderr_fd, "%s: %d Bluetooth devices are in use by other termios ble commands; try again when one ends\n",
                name, GUEST_BLE_CONNECTIONS_MAX);
    if (refused != 0)
        return GUEST_EXIT_BUSY;
    // Once iOS has let the old connection go, its end, if still to be
    // reported, is taken by the hub, never by this command.
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    enum ble_end end = wait_for(session, timeout, true, ^BOOL {
        return ![hub.closing containsObject:peripheral.identifier] ||
                peripheral.state == CBPeripheralStateDisconnected;
    });
    if (end == BLE_TIMEOUT) {
        guest_printf(stderr_fd, "%s: the previous connection to the device did not close within %g s\n", name, timeout);
        return GUEST_EXIT_BUSY;
    }
    if (end != BLE_DONE)
        return ended_status(end, stderr_fd, name, "", 0);
    double left = timeout - (CFAbsoluteTimeGetCurrent() - start);
    on_ble(^{
        session.peripheral = peripheral;
        peripheral.delegate = session;
        session.connecting = YES;
        [hub.central connectPeripheral:peripheral options:nil];
    });
    end = wait_for(session, MAX(left, 0.0), true, ^BOOL {
        return session.connected || session.failed;
    });
    if (end == BLE_TIMEOUT) {
        guest_printf(stderr_fd, "%s: the device did not connect within %g s; it may be out of range\n", name, timeout);
        return GUEST_BLE_EXIT_NOT_FOUND;
    }
    if (end != BLE_DONE)
        return ended_status(end, stderr_fd, name, "", 0);
    __block NSString *failure = nil;
    on_ble(^{
        failure = session.failed ? session.failure ?: @"unknown error" : nil;
    });
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: cannot connect to the device: %s\n", name, failure.UTF8String);
        return GUEST_BLE_EXIT_NOT_FOUND;
    }
    return 0;
}

// Lists the device's services (only service, when given) and their
// characteristics (only those in characteristics, when not nil), at most
// GUEST_BLE_SERVICES_MAX services; *more is the number left out.
static int discover(TermiosBleSession *session, CBUUID *service, NSArray<CBUUID *> *characteristics, double timeout,
        int stderr_fd, const char *name, NSUInteger *more) {
    on_ble(^{
        session.servicesDone = NO;
        session.failure = nil;
        [session.peripheral discoverServices:service != nil ? @[service] : nil];
    });
    enum ble_end end = wait_for(session, timeout, true, ^BOOL {
        return session.servicesDone;
    });
    if (end != BLE_DONE)
        return ended_status(end, stderr_fd, name, "the device did not list its services", timeout);
    __block NSString *failure = nil;
    __block NSUInteger left_out = 0;
    on_ble(^{
        failure = session.failure;
        if (failure != nil)
            return;
        NSArray<CBService *> *services = session.peripheral.services ?: @[];
        if (services.count > GUEST_BLE_SERVICES_MAX) {
            left_out = services.count - GUEST_BLE_SERVICES_MAX;
            services = [services subarrayWithRange:NSMakeRange(0, GUEST_BLE_SERVICES_MAX)];
        }
        session.characteristicsPending = (NSInteger) services.count;
        for (CBService *found in services)
            [session.peripheral discoverCharacteristics:characteristics forService:found];
    });
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: cannot list the services: %s\n", name, failure.UTF8String);
        return 1;
    }
    end = wait_for(session, timeout, true, ^BOOL {
        return session.characteristicsPending <= 0;
    });
    if (end != BLE_DONE)
        return ended_status(end, stderr_fd, name, "the device did not list its characteristics", timeout);
    on_ble(^{
        failure = session.failure;
    });
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: cannot list the characteristics: %s\n", name, failure.UTF8String);
        return 1;
    }
    if (more != NULL)
        *more = left_out;
    return 0;
}

// The services discover listed, at most GUEST_BLE_SERVICES_MAX. On the
// Bluetooth queue.
static NSArray<CBService *> *listed_services(TermiosBleSession *session) {
    NSArray<CBService *> *services = session.peripheral.services ?: @[];
    return services.count > GUEST_BLE_SERVICES_MAX ?
            [services subarrayWithRange:NSMakeRange(0, GUEST_BLE_SERVICES_MAX)] : services;
}

// The characteristic wanted (in service, when given); NULL after a message
// when there is none, or there are several and no service was given. With a
// service the device has more than once, the first the device lists is
// taken, and stderr says so. *properties are its properties, read on the
// Bluetooth queue.
static CBCharacteristic *find_characteristic(TermiosBleSession *session, NSString *service, NSString *wanted,
        int stderr_fd, const char *name, int *status, CBCharacteristicProperties *properties) {
    __block CBCharacteristic *found = nil;
    __block int matches = 0;
    __block CBCharacteristicProperties found_properties = 0;
    on_ble(^{
        for (CBService *candidate in listed_services(session)) {
            if (service != nil && ![uuid_text(candidate.UUID) isEqualToString:service])
                continue;
            for (CBCharacteristic *characteristic in candidate.characteristics) {
                if ([uuid_text(characteristic.UUID) isEqualToString:wanted]) {
                    if (found == nil) {
                        found = characteristic;
                        found_properties = characteristic.properties;
                    }
                    matches++;
                }
            }
        }
    });
    *properties = found_properties;
    if (matches == 1)
        return found;
    if (matches > 1 && service != nil) {
        guest_printf(stderr_fd, "%s: the device has characteristic %s %d times in service %s; the first is used\n", name,
                wanted.UTF8String, matches, service.UTF8String);
        return found;
    }
    if (matches > 1) {
        guest_printf(stderr_fd, "%s: characteristic %s is in several services; give --service\n", name, wanted.UTF8String);
        *status = GUEST_EXIT_USAGE;
    } else {
        guest_printf(stderr_fd, "%s: the device has no characteristic %s%s%s\n", name, wanted.UTF8String,
                service != nil ? " in service " : "", service != nil ? service.UTF8String : "");
        *status = 1;
    }
    return nil;
}

// Finds, connects and lists, up to a session ready for the action. *session
// is set whenever the command got that far, and must be ended.
static int open_device(const struct ble_device_spec *spec, CBUUID *service, NSArray<CBUUID *> *characteristics,
        double timeout, int stderr_fd, const char *name, TermiosBleSession *session, NSUInteger *more) {
    int status = bluetooth_ready(session, stderr_fd, name);
    if (status != 0)
        return status;
    CBPeripheral *peripheral = nil;
    status = find_device(session, spec, stderr_fd, name, &peripheral);
    if (status != 0)
        return status;
    status = connect_device(session, peripheral, timeout, stderr_fd, name);
    if (status != 0)
        return status;
    return discover(session, service, characteristics, timeout, stderr_fd, name, more);
}

static NSString *property_text(CBCharacteristicProperties bits) {
    NSArray *properties = guest_ble_properties(bits);
    return properties.count > 0 ? [properties componentsJoinedByString:@","] : @"none";
}

// --- scan ---

static int scan_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"service", "-s", true}, {"json", "-j", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "d:s:", long_options, mapped);
    __block double seconds = GUEST_BLE_SCAN_DEFAULT;
    __block bool json = false;
    NSMutableArray<CBUUID *> *filters = [NSMutableArray array];
    NSMutableArray<NSString *> *filter_texts = [NSMutableArray array];
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "d:s:j", ^bool(char option, const char *value) {
        struct ble_uuid uuid;
        switch (option) {
            case 'd': return parse_seconds(value, GUEST_BLE_SCAN_MAX, &seconds);
            case 'j': json = true; return true;
            case 's':
                if (!parse_uuid(value, &uuid) || filters.count >= GUEST_BLE_FILTERS_MAX)
                    return false;
                [filters addObject:uuid_object(uuid.bytes, uuid.length)];
                [filter_texts addObject:ble_uuid_text(&uuid)];
                return true;
        }
        return false;
    }, positional);
    if (count != 0) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    NSString *detail = [NSString stringWithFormat:@"scan for nearby Bluetooth devices for %g s%@", seconds,
            filter_texts.count > 0 ? [@" offering " stringByAppendingString:[filter_texts componentsJoinedByString:@", "]] :
            @""];
    int status = allow(stderr_fd, name, [@"Action: " stringByAppendingString:detail].UTF8String);
    if (status != 0)
        return status;
    TermiosBleSession *session = start_session();
    status = bluetooth_ready(session, stderr_fd, name);
    if (status == 0 && !start_scan(session, filters))
        status = scan_busy(stderr_fd, name);
    if (status == 0) {
        enum ble_end end = wait_for(session, seconds, true, ^BOOL {
            return NO;
        });
        if (end != BLE_TIMEOUT)
            status = ended_status(end, stderr_fd, name, "", 0);
    }
    stop_scan(session);
    NSMutableArray<NSDictionary *> *devices = [NSMutableArray array];
    __block BOOL full = NO;
    on_ble(^{
        for (NSUUID *identifier in session.seen) {
            NSDictionary *entry = session.seen[identifier];
            [devices addObject:guest_ble_device(identifier.UUIDString, entry[@"name"], [entry[@"rssi"] longValue],
                    [(NSOrderedSet *) entry[@"services"] array], [entry[@"connectable"] intValue])];
        }
        full = session.seenFull;
    });
    end_session(session);
    if (status != 0)
        return status;
    if (full)
        guest_printf(stderr_fd, "%s: more than %d devices were seen; the rest are not listed\n", name, GUEST_BLE_DEVICES_MAX);
    if (devices.count == 0 && !json)
        guest_printf(stderr_fd, "%s: no devices were seen within %g s\n", name, seconds);
    return write_all(stdout_fd, guest_ble_scan_output(devices, json)) ? 0 : 1;
}

// --- info ---

static int info_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {{"json", "-j", false}, {NULL, NULL, false}};
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "T:", long_options, mapped);
    __block double timeout = GUEST_BLE_TIMEOUT_DEFAULT;
    __block bool json = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "T:j", ^bool(char option, const char *value) {
        if (option == 'j') {
            json = true;
            return true;
        }
        return parse_seconds(value, GUEST_BLE_TIMEOUT_MAX, &timeout);
    }, positional);
    struct ble_device_spec spec;
    if (count != 1 || !parse_device(positional[0], &spec)) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int status = allow_device(stderr_fd, name, @"connect and list its services", nil, &spec);
    if (status != 0)
        return status;
    TermiosBleSession *session = start_session();
    NSUInteger more = 0;
    status = open_device(&spec, nil, nil, timeout, stderr_fd, name, session, &more);
    __block NSDictionary *device = nil;
    __block NSUInteger cut = 0;
    if (status == 0) {
        on_ble(^{
            NSMutableArray *services = [NSMutableArray array];
            for (CBService *service in listed_services(session)) {
                NSMutableArray *characteristics = [NSMutableArray array];
                for (CBCharacteristic *characteristic in service.characteristics) {
                    if (characteristics.count >= GUEST_BLE_CHARACTERISTICS_MAX) {
                        cut++;
                        continue;
                    }
                    [characteristics addObject:@{@"uuid": uuid_text(characteristic.UUID),
                            @"properties": guest_ble_properties(characteristic.properties)}];
                }
                [services addObject:@{@"uuid": uuid_text(service.UUID), @"characteristics": characteristics}];
            }
            CBPeripheral *peripheral = session.peripheral;
            device = @{@"identifier": peripheral.identifier.UUIDString ?: @"",
                    @"name": guest_ble_name(peripheral.name) ?: [NSNull null], @"services": services};
        });
    }
    end_session(session);
    if (status != 0)
        return status;
    if (more > 0)
        guest_printf(stderr_fd, "%s: %lu more services are not listed\n", name, (unsigned long) more);
    if (cut > 0)
        guest_printf(stderr_fd, "%s: %lu more characteristics are not listed\n", name, (unsigned long) cut);
    return write_all(stdout_fd, json ? guest_json_line(device) : guest_ble_info_text(device)) ? 0 : 1;
}

// --- read ---

// The arguments read, write and notify share: DEVICE CHARACTERISTIC,
// --service and -T.
struct ble_target {
    struct ble_device_spec device;
    struct ble_uuid characteristic, service;
    double timeout;
};

static bool parse_target(int count, char **positional, struct ble_target *target) {
    return count == 2 && parse_device(positional[0], &target->device) &&
            parse_uuid(positional[1], &target->characteristic);
}

// Opens the device and finds the target's characteristic.
static int open_target(const struct ble_target *target, int stderr_fd, const char *name, TermiosBleSession *session,
        CBCharacteristic **found, CBCharacteristicProperties *properties) {
    CBUUID *service = target->service.length > 0 ? uuid_object(target->service.bytes, target->service.length) : nil;
    CBUUID *wanted = uuid_object(target->characteristic.bytes, target->characteristic.length);
    int status = open_device(&target->device, service, @[wanted], target->timeout, stderr_fd, name, session, NULL);
    if (status != 0)
        return status;
    *found = find_characteristic(session, ble_uuid_text(&target->service), ble_uuid_text(&target->characteristic),
            stderr_fd, name, &status, properties);
    return *found != nil ? 0 : status;
}

static int read_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"service", "-s", true}, {"raw", "-r", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "s:T:", long_options, mapped);
    __block struct ble_target target = {.timeout = GUEST_BLE_TIMEOUT_DEFAULT};
    __block bool raw = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "s:T:r", ^bool(char option, const char *value) {
        switch (option) {
            case 's': return parse_uuid(value, &target.service);
            case 'T': return parse_seconds(value, GUEST_BLE_TIMEOUT_MAX, &target.timeout);
            case 'r': raw = true; return true;
        }
        return false;
    }, positional);
    if (!parse_target(count, positional, &target)) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int status = allow_device(stderr_fd, name, [@"read characteristic " stringByAppendingString:
            ble_uuid_text(&target.characteristic)], nil, &target.device);
    if (status != 0)
        return status;
    TermiosBleSession *session = start_session();
    CBCharacteristic *characteristic = nil;
    CBCharacteristicProperties properties = 0;
    status = open_target(&target, stderr_fd, name, session, &characteristic, &properties);
    if (status == 0 && !(properties & CBCharacteristicPropertyRead)) {
        guest_printf(stderr_fd, "%s: characteristic %s cannot be read (%s)\n", name,
                ble_uuid_text(&target.characteristic).UTF8String, property_text(properties).UTF8String);
        status = 1;
    }
    if (status == 0) {
        on_ble(^{
            session.watched = characteristic;
            session.following = NO;
            session.valueArrived = NO;
            session.failure = nil;
            [session.peripheral readValueForCharacteristic:characteristic];
        });
        // iOS may show its pairing prompt first; the read waits for it.
        enum ble_end end = wait_for(session, target.timeout, true, ^BOOL {
            return session.valueArrived;
        });
        status = ended_status(end, stderr_fd, name, "no value from the device", target.timeout);
    }
    __block NSData *value = nil;
    __block NSString *failure = nil;
    on_ble(^{
        value = session.value;
        failure = session.failure;
    });
    end_session(session);
    if (status != 0)
        return status;
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: cannot read the characteristic: %s\n", name, failure.UTF8String);
        return 1;
    }
    NSData *output = raw ? value : [[guest_ble_hex(value) stringByAppendingString:@"\n"]
            dataUsingEncoding:NSUTF8StringEncoding];
    return write_all(stdout_fd, output ?: [NSData data]) ? 0 : 1;
}

// --- write ---

// Waits until a write without response can be queued.
static int wait_can_send(TermiosBleSession *session, double timeout, int stderr_fd, const char *name) {
    enum ble_end end = wait_for(session, timeout, true, ^BOOL {
        return session.peripheral.canSendWriteWithoutResponse;
    });
    return ended_status(end, stderr_fd, name, "the device took no more data", timeout);
}

static int write_main(int argc, char **argv, int stdin_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"service", "-s", true}, {"no-response", "-n", false}, {"hex", "-x", true}, {"text", "-t", true},
        {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "s:T:x:t:", long_options, mapped);
    __block struct ble_target target = {.timeout = GUEST_BLE_TIMEOUT_DEFAULT};
    __block bool no_response = false;
    __block int sources = 0;
    __block NSData *data = nil;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "s:T:x:t:n", ^bool(char option, const char *value) {
        switch (option) {
            case 's': return parse_uuid(value, &target.service);
            case 'T': return parse_seconds(value, GUEST_BLE_TIMEOUT_MAX, &target.timeout);
            case 'n': no_response = true; return true;
            case 'x': {
                uint8_t bytes[GUEST_BLE_WRITE_MAX];
                char *argument = (char *) value;
                int length = guest_midi_parse_hex(1, &argument, bytes, sizeof(bytes));
                if (length < 0)
                    return false;
                data = [NSData dataWithBytes:bytes length:(NSUInteger) length];
                sources++;
                return true;
            }
            case 't':
                if (strlen(value) > GUEST_BLE_WRITE_MAX)
                    return false;
                data = [NSData dataWithBytes:value length:strlen(value)];
                sources++;
                return true;
        }
        return false;
    }, positional);
    bool from_stdin = count == 3 && strcmp(positional[2], "-") == 0;
    if (from_stdin) {
        count = 2;
        sources++;
    }
    if (sources != 1 || !parse_target(count, positional, &target)) {
        usage(stderr_fd, name);
        guest_printf(stderr_fd, "%s: give the bytes once: --hex HEX (at most %d bytes), --text TEXT or - for stdin\n",
                name, GUEST_BLE_WRITE_MAX);
        return GUEST_EXIT_USAGE;
    }
    if (from_stdin) {
        // Read before the permission prompt, so too much input is a usage
        // error that asks nothing.
        if (stdin_fd < 0) {
            guest_printf(stderr_fd, "%s: standard input cannot be read here; pipe the bytes in\n", name);
            return GUEST_EXIT_USAGE;
        }
        data = guest_read_fd(stdin_fd, GUEST_BLE_WRITE_MAX);
        if (data == nil) {
            if (guest_cancelled())
                return 1;
            guest_printf(stderr_fd, "%s: standard input holds more than %d bytes, or cannot be read\n", name,
                    GUEST_BLE_WRITE_MAX);
            return GUEST_EXIT_USAGE;
        }
    }
    int status = allow_device(stderr_fd, name, [NSString stringWithFormat:@"write %lu byte%s to characteristic %@",
            (unsigned long) data.length, data.length == 1 ? "" : "s", ble_uuid_text(&target.characteristic)], data,
            &target.device);
    if (status != 0)
        return status;
    TermiosBleSession *session = start_session();
    CBCharacteristic *characteristic = nil;
    CBCharacteristicProperties properties = 0;
    status = open_target(&target, stderr_fd, name, session, &characteristic, &properties);
    CBCharacteristicWriteType type = no_response ? CBCharacteristicWriteWithoutResponse :
            CBCharacteristicWriteWithResponse;
    CBCharacteristicProperties needed = no_response ? CBCharacteristicPropertyWriteWithoutResponse :
            CBCharacteristicPropertyWrite;
    if (status == 0 && !(properties & needed)) {
        guest_printf(stderr_fd, "%s: characteristic %s takes no writes %s (%s)\n", name,
                ble_uuid_text(&target.characteristic).UTF8String,
                no_response ? "without response" : "with response; try --no-response",
                property_text(properties).UTF8String);
        status = 1;
    }
    __block NSUInteger maximum = 0;
    if (status == 0) {
        on_ble(^{
            maximum = [session.peripheral maximumWriteValueLengthForType:type];
        });
        if (data.length > maximum) {
            guest_printf(stderr_fd, "%s: this connection takes at most %lu bytes in one write%s\n", name,
                    (unsigned long) maximum, no_response ? " without response" : "");
            status = GUEST_EXIT_USAGE;
        }
    }
    if (status == 0 && no_response)
        status = wait_can_send(session, target.timeout, stderr_fd, name);
    if (status == 0) {
        on_ble(^{
            session.writeDone = NO;
            session.failure = nil;
            [session.peripheral writeValue:data forCharacteristic:characteristic type:type];
        });
        if (no_response) {
            // No answer comes; once the queue takes more, this write has
            // gone out, and a moment more lets it reach the device.
            status = wait_can_send(session, target.timeout, stderr_fd, name);
            dispatch_semaphore_t never = dispatch_semaphore_create(0);
            if (status == 0)
                guest_wait(never, 0.25);
        } else {
            enum ble_end end = wait_for(session, target.timeout, true, ^BOOL {
                return session.writeDone;
            });
            status = ended_status(end, stderr_fd, name, "the device did not confirm the write", target.timeout);
        }
    }
    __block NSString *failure = nil;
    on_ble(^{
        failure = session.failure;
    });
    end_session(session);
    if (status == 0 && failure != nil) {
        guest_printf(stderr_fd, "%s: the write failed: %s\n", name, failure.UTF8String);
        return 1;
    }
    return status;
}

// --- notify and uart: values as they come ---

// Subscribes to session.watched; its values go to session.output.
static int follow(TermiosBleSession *session, bool raw, unsigned long limit, double timeout, int stderr_fd,
        const char *name) {
    __block NSString *failure = nil;
    on_ble(^{
        session.following = YES;
        session.raw = raw;
        session.limit = limit;
        session.received = 0;
        session.output = [[GuestPendingOutput alloc] initWithLimit:GUEST_BLE_QUEUE_MAX];
        session.notifyDone = NO;
        session.failure = nil;
        session.subscribed = YES;
        [session.peripheral setNotifyValue:YES forCharacteristic:session.watched];
    });
    enum ble_end end = wait_for(session, timeout, true, ^BOOL {
        return session.notifyDone;
    });
    int status = ended_status(end, stderr_fd, name, "the device did not start notifications", timeout);
    if (status != 0)
        return status;
    on_ble(^{
        failure = session.failure;
    });
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: cannot follow the characteristic: %s\n", name, failure.UTF8String);
        return 1;
    }
    return 0;
}

// Writes what the reader takes now. 0 to go on, or the status to end with.
// Values a slow reader cost are reported once.
static int pass_on(TermiosBleSession *session, int stdout_fd, int stderr_fd, const char *name, bool *reported,
        const char *what) {
    GuestPendingOutput *output = session.output;
    if (![output flushNow:stdout_fd] || guest_stdout_reader_gone())
        return 128 + SIGPIPE;
    if (!*reported && output.dropped > 0) {
        guest_printf(stderr_fd, "%s: %s were dropped: the output is read too slowly\n", name, what);
        *reported = true;
    }
    return 0;
}

// Once the device is let go, what arrived may wait for the reader, unless
// the reader is gone or the command was interrupted.
static void finish_output(GuestPendingOutput *output, bool following, int status, int stdout_fd) {
    if (following && output != nil && status != 128 + SIGPIPE && !guest_cancelled())
        [output flushAll:stdout_fd cancelled:^bool { return guest_cancelled(); }];
}

static bool parse_count(const char *text, unsigned long *count) {
    char *end = NULL;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || end == text || *end != '\0' || errno != 0 || value < 1 ||
            value > GUEST_BLE_COUNT_MAX)
        return false;
    *count = value;
    return true;
}

static int notify_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"service", "-s", true}, {"count", "-c", true}, {"raw", "-r", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "s:T:d:c:", long_options, mapped);
    __block struct ble_target target = {.timeout = GUEST_BLE_TIMEOUT_DEFAULT};
    __block bool raw = false;
    __block double seconds = 0;
    __block unsigned long limit = 0;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "s:T:d:c:r", ^bool(char option, const char *value) {
        switch (option) {
            case 's': return parse_uuid(value, &target.service);
            case 'T': return parse_seconds(value, GUEST_BLE_TIMEOUT_MAX, &target.timeout);
            case 'd': return parse_seconds(value, GUEST_BLE_NOTIFY_MAX, &seconds);
            case 'c': return parse_count(value, &limit);
            case 'r': raw = true; return true;
        }
        return false;
    }, positional);
    if (!parse_target(count, positional, &target)) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int status = allow_device(stderr_fd, name, [@"follow characteristic " stringByAppendingString:
            ble_uuid_text(&target.characteristic)], nil, &target.device);
    if (status != 0)
        return status;
    TermiosBleSession *session = start_session();
    CBCharacteristic *characteristic = nil;
    CBCharacteristicProperties properties = 0;
    status = open_target(&target, stderr_fd, name, session, &characteristic, &properties);
    if (status == 0 && !(properties & (CBCharacteristicPropertyNotify | CBCharacteristicPropertyIndicate))) {
        guest_printf(stderr_fd, "%s: characteristic %s sends no notifications (%s)\n", name,
                ble_uuid_text(&target.characteristic).UTF8String, property_text(properties).UTF8String);
        status = 1;
    }
    if (status == 0) {
        on_ble(^{
            session.watched = characteristic;
        });
        status = follow(session, raw, limit, target.timeout, stderr_fd, name);
    }
    // Until the time, the count, an interrupt, or the end of the device.
    CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
    bool reported = false, printing = status == 0;
    while (status == 0) {
        double left = seconds > 0 ? seconds - (CFAbsoluteTimeGetCurrent() - begin) : BLE_TICK;
        enum ble_end end = wait_for(session, MAX(0.0, MIN(left, BLE_TICK)), true, ^BOOL {
            return session.limit > 0 && session.received >= session.limit;
        });
        status = pass_on(session, stdout_fd, stderr_fd, name, &reported, "values");
        if (status != 0 || end == BLE_DONE)
            break;
        if (end != BLE_TIMEOUT) {
            status = ended_status(end, stderr_fd, name, "", 0);
            break;
        }
        if (seconds > 0 && CFAbsoluteTimeGetCurrent() - begin >= seconds)
            break;
    }
    GuestPendingOutput *output = session.output;
    end_session(session);
    finish_output(output, printing, status, stdout_fd);
    return status;
}

// --- uart ---

static int uart_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"service", "-s", true}, {"rx", "-r", true}, {"tx", "-t", true}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "s:r:t:T:d:", long_options, mapped);
    __block struct ble_uuid service = {.length = 0}, rx = {.length = 0}, tx = {.length = 0};
    __block double timeout = GUEST_BLE_TIMEOUT_DEFAULT, seconds = 0;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "s:r:t:T:d:", ^bool(char option, const char *value) {
        switch (option) {
            case 's': return parse_uuid(value, &service);
            case 'r': return parse_uuid(value, &rx);
            case 't': return parse_uuid(value, &tx);
            case 'T': return parse_seconds(value, GUEST_BLE_TIMEOUT_MAX, &timeout);
            case 'd': return parse_seconds(value, GUEST_BLE_UART_MAX, &seconds);
        }
        return false;
    }, positional);
    struct ble_device_spec spec;
    int given = (service.length > 0) + (rx.length > 0) + (tx.length > 0);
    if (count != 1 || !parse_device(positional[0], &spec) || (given != 0 && given != 3)) {
        usage(stderr_fd, name);
        if (given != 0 && given != 3)
            guest_printf(stderr_fd, "%s: give --service, --rx and --tx together, or none for the Nordic UART Service\n",
                    name);
        return GUEST_EXIT_USAGE;
    }
    if (given == 0) {
        parse_uuid(UART_SERVICE, &service);
        parse_uuid(UART_RX, &rx);
        parse_uuid(UART_TX, &tx);
    }
    int status = allow_device(stderr_fd, name, [@"exchange data through service " stringByAppendingString:
            ble_uuid_text(&service)], nil, &spec);
    if (status != 0)
        return status;
    NSString *service_text = ble_uuid_text(&service), *rx_text = ble_uuid_text(&rx), *tx_text = ble_uuid_text(&tx);
    TermiosBleSession *session = start_session();
    status = open_device(&spec, uuid_object(service.bytes, service.length),
            @[uuid_object(rx.bytes, rx.length), uuid_object(tx.bytes, tx.length)], timeout, stderr_fd, name, session,
            NULL);
    CBCharacteristic *input_end = nil, *output_end = nil;
    CBCharacteristicProperties input_properties = 0, output_properties = 0;
    if (status == 0)
        input_end = find_characteristic(session, service_text, rx_text, stderr_fd, name, &status, &input_properties);
    if (status == 0)
        output_end = find_characteristic(session, service_text, tx_text, stderr_fd, name, &status, &output_properties);
    bool without = input_end != nil && (input_properties & CBCharacteristicPropertyWriteWithoutResponse);
    if (status == 0 && !without && !(input_properties & CBCharacteristicPropertyWrite)) {
        guest_printf(stderr_fd, "%s: characteristic %s takes no writes (%s)\n", name, rx_text.UTF8String,
                property_text(input_properties).UTF8String);
        status = 1;
    }
    if (status == 0 && !(output_properties & (CBCharacteristicPropertyNotify | CBCharacteristicPropertyIndicate))) {
        guest_printf(stderr_fd, "%s: characteristic %s sends no notifications (%s)\n", name, tx_text.UTF8String,
                property_text(output_properties).UTF8String);
        status = 1;
    }
    bool following = false;
    if (status == 0) {
        on_ble(^{
            session.watched = output_end;
        });
        status = follow(session, true, 0, timeout, stderr_fd, name);
        following = status == 0;
    }
    CBCharacteristicWriteType type = without ? CBCharacteristicWriteWithoutResponse : CBCharacteristicWriteWithResponse;
    // Pieces the size of one packet, which every device of this kind takes.
    __block NSUInteger piece = 0;
    if (status == 0) {
        on_ble(^{
            piece = [session.peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse];
        });
    }
    bool eof = stdin_fd < 0, reported = false;
    if (status == 0 && stdin_fd < 0)
        guest_printf(stderr_fd, "%s: standard input cannot be read here (pipe input in to send it); receiving only\n",
                name);
    NSMutableData *input = [NSMutableData data];
    // With -d, until that time whatever happens. Without it, once the input
    // has ended and gone out, until the device has sent nothing for
    // GUEST_BLE_UART_QUIET, and at most timeout after the input went out.
    CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent(), sent_at = 0, quiet_since = 0;
    bool all_sent = false;
    unsigned long received = 0;
    while (status == 0) {
        // Standard input, while there is room: a slow device holds the
        // input back rather than losing it.
        if (!eof && input.length < GUEST_BLE_UART_INPUT_MAX) {
            struct pollfd ready = {.fd = stdin_fd, .events = POLLIN};
            if (poll(&ready, 1, 0) > 0) {
                char buffer[GUEST_BLE_UART_INPUT_MAX];
                ssize_t n = read(stdin_fd, buffer, GUEST_BLE_UART_INPUT_MAX - input.length);
                if (n > 0)
                    [input appendBytes:buffer length:(NSUInteger) n];
                else if (n == 0 || (errno != EINTR && errno != EAGAIN))
                    eof = true;
            }
        }
        // To the device, one piece at a time as it takes them.
        while (input.length > 0) {
            __block NSUInteger sent = 0;
            on_ble(^{
                CBPeripheral *peripheral = session.peripheral;
                if (peripheral == nil || session.disconnected || session.writing ||
                        (without && !peripheral.canSendWriteWithoutResponse))
                    return;
                NSData *next = guest_ble_split(input, piece).firstObject;
                sent = next.length;
                if (!without) {
                    session.writing = YES;
                    session.writeStarted = CFAbsoluteTimeGetCurrent();
                }
                [peripheral writeValue:next forCharacteristic:input_end type:type];
            });
            if (sent == 0)
                break;
            [input replaceBytesInRange:NSMakeRange(0, sent) withBytes:NULL length:0];
        }
        __block NSString *failure = nil;
        __block BOOL writing = NO;
        __block CFAbsoluteTime started = 0;
        on_ble(^{
            failure = session.failure;
            writing = session.writing;
            started = session.writeStarted;
        });
        if (failure != nil) {
            guest_printf(stderr_fd, "%s: the write failed: %s\n", name, failure.UTF8String);
            status = 1;
            break;
        }
        if (writing && CFAbsoluteTimeGetCurrent() - started > timeout) {
            guest_printf(stderr_fd, "%s: the device did not confirm a write within %g s\n", name, timeout);
            status = GUEST_EXIT_TIMEOUT;
            break;
        }
        status = pass_on(session, stdout_fd, stderr_fd, name, &reported, "bytes from the device");
        if (status != 0)
            break;
        CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
        if (seconds > 0 && now - begin >= seconds)
            break;
        if (!all_sent && eof && stdin_fd >= 0 && input.length == 0 && !writing) {
            // All input is sent: once the queue takes more, it has gone out.
            if (without)
                status = wait_can_send(session, timeout, stderr_fd, name);
            if (status != 0)
                break;
            all_sent = true;
            sent_at = quiet_since = now = CFAbsoluteTimeGetCurrent();
        }
        if (all_sent && seconds <= 0) {
            __block unsigned long arrived = 0;
            on_ble(^{
                arrived = session.received;
            });
            if (arrived != received) {
                received = arrived;
                quiet_since = now;
            }
            if (now - quiet_since >= GUEST_BLE_UART_QUIET || now - sent_at >= timeout)
                break;
        }
        enum ble_end end = wait_for(session, UART_TICK, true, ^BOOL {
            return NO;
        });
        if (end != BLE_TIMEOUT) {
            status = ended_status(end, stderr_fd, name, "", 0);
            break;
        }
    }
    GuestPendingOutput *output = session.output;
    end_session(session);
    finish_output(output, following, status, stdout_fd);
    return status;
}

int guest_ble_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        usage(stdout_fd, name);
        guest_printf(stdout_fd, "Finds nearby Bluetooth LE devices, lists a device's services, reads, writes\n"
                "and follows its characteristics, and passes bytes to and from a serial-style\n"
                "device (the Nordic UART Service by default). DEVICE is an identifier from scan\n"
                "or name:TEXT; UUIDs are 4 hex digits or the 36-character form. Values print as\n"
                "hex unless --raw. scan -d defaults to %d s (at most %d); -T limits connecting\n"
                "and each step (default %d s, at most %d). Needs the bluetooth permission\n"
                "(Settings > Permissions; off by default) and Termios in front. Exit status 8:\n"
                "Bluetooth is off or not allowed; 9: the device was not found or disconnected.\n",
                GUEST_BLE_SCAN_DEFAULT, GUEST_BLE_SCAN_MAX, GUEST_BLE_TIMEOUT_DEFAULT, GUEST_BLE_TIMEOUT_MAX);
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "";
    @autoreleasepool {
        if (strcmp(action, "scan") == 0)
            return scan_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "info") == 0)
            return info_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "read") == 0)
            return read_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "write") == 0)
            return write_main(argc - 1, argv + 1, stdin_fd, stderr_fd, name);
        if (strcmp(action, "notify") == 0)
            return notify_main(argc - 1, argv + 1, stdout_fd, stderr_fd, name);
        if (strcmp(action, "uart") == 0)
            return uart_main(argc - 1, argv + 1, stdin_fd, stdout_fd, stderr_fd, name);
    }
    usage(stderr_fd, name);
    return GUEST_EXIT_USAGE;
}

#endif
