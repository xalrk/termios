// Keep-alive through the audio background mode: a playback session that mixes
// with other apps' audio, driving an engine that renders silence. iOS keeps an
// app with the audio background mode running while its session is active and
// playing. Apple's engineers describe playing silence for this purpose as not
// a supported technique, so behaviour is checked on each device and reported:
// interruptions (calls, alarms, Siri), a reset of the media services, route
// and configuration changes, and another part of the app changing the shared
// session all stop the engine, and the health check restarts it.
//
// The session is the app's only one (AVAudioSession.sharedInstance). Other
// code that plays or records audio (termios say, recording) must not set its
// category or call setActive: itself; it calls
// keepalive_audio_session_begin_use() before and _end_use() after (KeepAlive.h).
// While the keep-alive holds audio, those helpers keep MixWithOthers in the
// options (and drop DuckOthers, whose ducking would last as long as the
// session stays active), never deactivate the session, and give it back to
// the keep-alive's configuration when the last user ends. Without the
// keep-alive they behave like the code they replace: speech ducks other audio
// and the session is deactivated afterwards with NotifyOthersOnDeactivation.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <stdatomic.h>
#include <time.h>
#import "KeepAlive.h"
#import "KeepAliveInternal.h"

#define HEALTH_SECONDS 15
#define STALL_SECONDS 10

static _Atomic uint64_t last_render_ns;

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

@interface KeepAliveAudio ()
@property AVAudioEngine *engine;
@property AVAudioSourceNode *source;
@property NSTimer *health;
@property (readwrite) BOOL wanted;
@property (readwrite, copy) NSString *state;
@property (readwrite) NSUInteger interruptions;
@property (readwrite) NSUInteger restarts;
@property BOOL interrupted;
// Uses of the session by other code in progress; while above 0 the category
// belongs to them and is left alone here.
@property NSUInteger borrowed;
- (void)restart:(NSString *)why;
@end

@implementation KeepAliveAudio

+ (instancetype)shared {
    static KeepAliveAudio *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [KeepAliveAudio new];
    });
    return shared;
}

- (instancetype)init {
    if (self = [super init]) {
        _state = @"off";
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        AVAudioSession *session = AVAudioSession.sharedInstance;
        [center addObserver:self selector:@selector(interruption:)
                name:AVAudioSessionInterruptionNotification object:session];
        [center addObserver:self selector:@selector(mediaServicesReset:)
                name:AVAudioSessionMediaServicesWereResetNotification object:session];
        [center addObserver:self selector:@selector(routeChange:)
                name:AVAudioSessionRouteChangeNotification object:session];
        [center addObserver:self selector:@selector(becameActive:)
                name:UIApplicationDidBecomeActiveNotification object:nil];
    }
    return self;
}

- (BOOL)running {
    return self.engine.isRunning && !self.interrupted;
}

- (double)lastRenderAge {
    uint64_t last = atomic_load_explicit(&last_render_ns, memory_order_relaxed);
    if (last == 0 || !self.wanted)
        return -1;
    return (double) (now_ns() - last) / 1e9;
}

- (AVAudioEngine *)makeEngine {
    AVAudioEngine *engine = [AVAudioEngine new];
    AVAudioFormat *output = [engine.outputNode inputFormatForBus:0];
    double rate = output.sampleRate > 0 ? output.sampleRate : 44100;
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:rate channels:1];
    self.source = [[AVAudioSourceNode alloc] initWithFormat:format renderBlock:
            ^OSStatus(BOOL *isSilence, const AudioTimeStamp *timestamp, AVAudioFrameCount frames,
                    AudioBufferList *data) {
        (void) timestamp;
        (void) frames;
        for (UInt32 i = 0; i < data->mNumberBuffers; i++)
            memset(data->mBuffers[i].mData, 0, data->mBuffers[i].mDataByteSize);
        *isSilence = YES;
        atomic_store_explicit(&last_render_ns, now_ns(), memory_order_relaxed);
        return noErr;
    }];
    [engine attachNode:self.source];
    [engine connect:self.source to:engine.mainMixerNode format:format];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(configurationChange:)
            name:AVAudioEngineConfigurationChangeNotification object:engine];
    return engine;
}

- (void)discardEngine {
    if (self.engine == nil)
        return;
    [NSNotificationCenter.defaultCenter removeObserver:self name:AVAudioEngineConfigurationChangeNotification
            object:self.engine];
    [self.engine stop];
    self.engine = nil;
    self.source = nil;
}

// Configures and activates the session and starts the engine. Main thread.
- (BOOL)activate {
    NSError *error = nil;
    AVAudioSession *session = AVAudioSession.sharedInstance;
    // Mixing leaves the user's music playing and lets the session start
    // from the background, where a non-mixable session is refused. While
    // speech or recording borrows the session, its category stays theirs.
    if (self.borrowed == 0 && ![session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeDefault
                options:AVAudioSessionCategoryOptionMixWithOthers error:&error]) {
        self.state = [NSString stringWithFormat:@"cannot set the audio category: %@", error.localizedDescription];
        return NO;
    }
    // Fewer, larger buffers cost less battery.
    [session setPreferredIOBufferDuration:0.1 error:nil];
    if (![session setActive:YES error:&error]) {
        self.state = [NSString stringWithFormat:@"cannot activate the audio session: %@",
                error.localizedDescription];
        return NO;
    }
    if (self.engine == nil)
        self.engine = [self makeEngine];
    if (!self.engine.isRunning && ![self.engine startAndReturnError:&error]) {
        self.state = [NSString stringWithFormat:@"cannot start the audio engine: %@", error.localizedDescription];
        [self discardEngine];
        return NO;
    }
    self.interrupted = NO;
    self.state = @"playing silence";
    return YES;
}

- (void)start {
    if (!self.wanted) {
        self.wanted = YES;
        atomic_store_explicit(&last_render_ns, 0, memory_order_relaxed);
        self.health = [NSTimer scheduledTimerWithTimeInterval:HEALTH_SECONDS target:self
                selector:@selector(check) userInfo:nil repeats:YES];
        self.health.tolerance = 5;
    }
    if (!self.running)
        [self activate];
}

- (void)stop {
    if (!self.wanted)
        return;
    self.wanted = NO;
    [self.health invalidate];
    self.health = nil;
    [self discardEngine];
    [AVAudioSession.sharedInstance setActive:NO error:nil];
    self.state = @"off";
}

- (void)restart:(NSString *)why {
    if (!self.wanted)
        return;
    NSLog(@"keep-alive audio: restarting (%@)", why);
    self.restarts++;
    [self discardEngine];
    [self activate];
}

// Health check: the engine stops without notice when another part of the app
// deactivates the shared session or changes its category.
- (void)check {
    if (!self.wanted || self.interrupted)
        return;
    double age = self.lastRenderAge;
    if (!self.engine.isRunning)
        [self restart:@"engine stopped"];
    else if (age > STALL_SECONDS)
        [self restart:@"no audio rendered"];
    else if (self.borrowed == 0 &&
            !(AVAudioSession.sharedInstance.categoryOptions & AVAudioSessionCategoryOptionMixWithOthers))
        [self restart:@"session no longer mixes"];
}

- (void)interruption:(NSNotification *)notification {
    NSUInteger type = [notification.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];
    if (type == AVAudioSessionInterruptionTypeBegan) {
        self.interruptions++;
        if (!self.wanted)
            return;
        self.interrupted = YES;
        self.state = @"interrupted (call, alarm or another app)";
        journal_event(@"audio-interrupted", @"");
    } else if (type == AVAudioSessionInterruptionTypeEnded) {
        if (!self.wanted)
            return;
        // Restart regardless of the resume hint: silence never competes with
        // what interrupted it. A begin may have no matching end; the health
        // check and returning to the foreground also restart.
        self.interrupted = NO;
        [self restart:@"interruption ended"];
        journal_event(@"audio-resumed", self.running ? @"playing" : self.state);
    }
}

- (void)mediaServicesReset:(NSNotification *)notification {
    // Every audio object must be created again.
    self.engine = nil;
    self.source = nil;
    [self restart:@"media services reset"];
}

- (void)configurationChange:(NSNotification *)notification {
    [self restart:@"configuration changed"];
}

- (void)routeChange:(NSNotification *)notification {
    // Posted on a secondary thread.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.wanted && !self.interrupted && !self.engine.isRunning)
            [self restart:@"route changed"];
    });
}

- (void)becameActive:(NSNotification *)notification {
    if (self.wanted && !self.running) {
        self.interrupted = NO;
        [self restart:@"returned to the foreground"];
    }
}

@end

// --- Sharing the session (see the comment at the top) ---

// Main thread.
static NSUInteger session_users;

bool keepalive_audio_session_begin_use(KeepAliveAudioUse use, NSString **error) {
    KeepAliveAudio *audio = KeepAliveAudio.shared;
    bool keeping = audio.wanted;
    AVAudioSession *session = AVAudioSession.sharedInstance;
    NSError *failure = nil;
    BOOL ok;
    if (use == KeepAliveAudioUseRecording) {
        AVAudioSessionCategoryOptions options = AVAudioSessionCategoryOptionDefaultToSpeaker;
        if (keeping)
            options |= AVAudioSessionCategoryOptionMixWithOthers;
        ok = [session setCategory:AVAudioSessionCategoryPlayAndRecord mode:AVAudioSessionModeDefault
                options:options error:&failure];
    } else {
        // Ducking lasts while the session is active, and the keep-alive keeps
        // it active: with the keep-alive, speech mixes at full volume instead.
        AVAudioSessionCategoryOptions options = keeping ? AVAudioSessionCategoryOptionMixWithOthers :
                AVAudioSessionCategoryOptionDuckOthers;
        ok = [session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeSpokenAudio
                options:options error:&failure];
    }
    if (ok)
        ok = [session setActive:YES error:&failure];
    if (!ok) {
        if (error != NULL)
            *error = failure.localizedDescription ?: @"audio session refused";
        if (keeping && session_users == 0)
            [audio restart:@"shared use refused"];
        return false;
    }
    session_users++;
    audio.borrowed = session_users;
    return true;
}

void keepalive_audio_session_end_use(void) {
    if (session_users == 0)
        return;
    KeepAliveAudio *audio = KeepAliveAudio.shared;
    audio.borrowed = --session_users;
    if (session_users > 0)
        return;
    if (audio.wanted)
        [audio restart:@"shared use ended"]; // its category again; never deactivated
    else
        [AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                error:nil];
}

#endif
