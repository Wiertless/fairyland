// The iPad's side of lxk's sound card (cfg->audio_start / audio_stop): one Audio Queue per direction, which also
// converts the guest's sample rate and format. While it cannot run (interruption, another app's session, the
// background, the microphone not allowed yet) lxk gets no calls and moves the stream on the clock, so guests keep
// going; the queues are started again when the system lets them.
// [VERIFY on iPad: all of it]
#import <AVFAudio/AVFAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <UIKit/UIKit.h>
#include "lxk.h"
#include "run.h"
#include <stdatomic.h>

#define NBUF 3

static struct stream {
	int token;  // 0: closed
	AudioQueueRef q;
	uint32_t rate, ch, frame_bytes, frames;  // frames: per buffer (5 ms)
	int format;
	_Atomic uint32_t latency;
} streams[2];
static NSLock *lock;  // streams, against the notifications; never taken in a queue's callback

#define LOGA(...) (cfg_log ? cfg_log(__VA_ARGS__) : (void)0)
static lxk_log_fn cfg_log;

// Frames behind the ones a callback hands over: the other buffers, and the device's own delay
static void set_latency(struct stream *s, int capture) {
	AVAudioSession *a = AVAudioSession.sharedInstance;
	double dev = (capture ? a.inputLatency : a.outputLatency) + a.IOBufferDuration;
	atomic_store(&s->latency, (uint32_t)(dev * s->rate) + (capture ? 0 : (NBUF - 1) * s->frames));
}

static void play_cb(void *u, AudioQueueRef q, AudioQueueBufferRef b) {
	struct stream *s = u;
	memset(b->mAudioData, 0, b->mAudioDataBytesCapacity);
	b->mAudioDataByteSize = s->frames * s->frame_bytes;
	lxk_audio_io(s->token, b->mAudioData, s->frames, atomic_load(&s->latency));
	AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void record_cb(void *u, AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp *t, UInt32 n,
                      const AudioStreamPacketDescription *d) {
	(void)t; (void)n; (void)d;
	struct stream *s = u;
	lxk_audio_io(s->token, b->mAudioData, b->mAudioDataByteSize / s->frame_bytes, atomic_load(&s->latency));
	AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void session(void) {  // caller holds lock
	AVAudioSession *a = AVAudioSession.sharedInstance;
	NSError *e = nil;
	if (streams[1].token && AVAudioApplication.sharedInstance.recordPermission == AVAudioApplicationRecordPermissionGranted)
		[a setCategory:AVAudioSessionCategoryPlayAndRecord
		   withOptions:AVAudioSessionCategoryOptionMixWithOthers | AVAudioSessionCategoryOptionDefaultToSpeaker |
		               AVAudioSessionCategoryOptionAllowBluetoothA2DP
		         error:&e];
	else [a setCategory:AVAudioSessionCategoryPlayback withOptions:AVAudioSessionCategoryOptionMixWithOthers error:&e];
	if (e) LOGA("[sound] session category: %s", e.localizedDescription.UTF8String);
	[a setPreferredIOBufferDuration:streams[0].token || streams[1].token ? 0.005 : 0.1 error:&e];  // only silence: wake up rarely
	if (![a setActive:YES error:&e]) LOGA("[sound] session activate: %s", e.localizedDescription.UTF8String);
}

static void dispose(struct stream *s) {  // caller holds lock
	if (s->q) AudioQueueDispose(s->q, true);  // synchronous: no callback runs once it returns
	s->q = NULL;
}

// Makes and starts the queue of an open stream. 0 = ok; caller holds lock.
static int run_queue(int capture) {
	struct stream *s = &streams[capture];
	if (!s->token) return 0;
	if (capture && AVAudioApplication.sharedInstance.recordPermission != AVAudioApplicationRecordPermissionGranted) return 0;
	session();
	OSStatus r = 0;
	if (!s->q) {
		AudioStreamBasicDescription f = {
		    .mSampleRate = s->rate, .mFormatID = kAudioFormatLinearPCM,
		    .mFormatFlags = kAudioFormatFlagIsPacked | (s->format == LXK_AUDIO_FLOAT ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger),
		    .mBytesPerPacket = s->frame_bytes, .mFramesPerPacket = 1, .mBytesPerFrame = s->frame_bytes,
		    .mChannelsPerFrame = s->ch, .mBitsPerChannel = s->format == LXK_AUDIO_S16 ? 16 : 32};
		r = capture ? AudioQueueNewInput(&f, record_cb, s, NULL, NULL, 0, &s->q)
		            : AudioQueueNewOutput(&f, play_cb, s, NULL, NULL, 0, &s->q);
		uint32_t bytes = s->frames * s->frame_bytes;
		for (int i = 0; !r && i < NBUF; i++) {
			AudioQueueBufferRef b;
			if ((r = AudioQueueAllocateBuffer(s->q, bytes, &b))) break;
			// playback starts on silence, so that the guest is asked for one buffer at a time from the start
			if (!capture) memset(b->mAudioData, 0, bytes), b->mAudioDataByteSize = bytes;
			r = AudioQueueEnqueueBuffer(s->q, b, 0, NULL);
		}
		if (r) { LOGA("[sound] audio queue: %d", (int)r); dispose(s); return (int)r; }
	}
	set_latency(s, capture);
	if ((r = AudioQueueStart(s->q, NULL))) LOGA("[sound] audio queue start: %d (tried again when the app is active)", (int)r);
	return 0;  // kept: a queue that cannot start now is started by the next notification
}

// ---- running on in the background ----
// iOS suspends an app that is not in front unless it plays audio (Info.plist: UIBackgroundModes). While this is on, a
// queue plays silence, mixed with what other apps play. It costs battery, so it is off unless the user asks.
// [VERIFY]: the extension processes the guests live in are left running as well (spikes/app/suspend.sh --keep)
static AudioQueueRef quiet;
static int keep;
static void quiet_cb(void *u, AudioQueueRef q, AudioQueueBufferRef b) { (void)u; AudioQueueEnqueueBuffer(q, b, 0, NULL); }
static void quiet_run(void) {  // caller holds lock
	if (!keep) return;
	session();
	if (!quiet) {
		AudioStreamBasicDescription f = {.mSampleRate = 8000, .mFormatID = kAudioFormatLinearPCM,
		    .mFormatFlags = kAudioFormatFlagIsPacked | kAudioFormatFlagIsSignedInteger, .mBytesPerPacket = 2, .mFramesPerPacket = 1,
		    .mBytesPerFrame = 2, .mChannelsPerFrame = 1, .mBitsPerChannel = 16};
		if (AudioQueueNewOutput(&f, quiet_cb, NULL, NULL, NULL, 0, &quiet)) { quiet = NULL; return; }
		for (int i = 0; i < 2; i++) {
			AudioQueueBufferRef b;
			if (AudioQueueAllocateBuffer(quiet, 16000, &b)) break;  // a second
			memset(b->mAudioData, 0, 16000);
			b->mAudioDataByteSize = 16000;
			AudioQueueEnqueueBuffer(quiet, b, 0, NULL);
		}
	}
	OSStatus r = AudioQueueStart(quiet, NULL);
	if (r) LOGA("[sound] background silence: %d", (int)r);
}
static void quiet_end(void) {
	if (quiet) AudioQueueDispose(quiet, true);
	quiet = NULL;
}

static void resume(int remake) {
	[lock lock];
	if (remake) quiet_end();
	quiet_run();
	for (int i = 0; i < 2; i++) {
		if (remake) dispose(&streams[i]);
		run_queue(i);
	}
	[lock unlock];
}

static void observe(void) {
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		lock = [NSLock new];
		NSNotificationCenter *n = NSNotificationCenter.defaultCenter;
		NSOperationQueue *main = NSOperationQueue.mainQueue;
		[n addObserverForName:AVAudioSessionInterruptionNotification object:nil queue:main usingBlock:^(NSNotification *note) {
			if ([note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] == AVAudioSessionInterruptionTypeEnded) resume(0);
		}];
		// new headphones, Bluetooth: the queue follows by itself, its delay changes
		[n addObserverForName:AVAudioSessionRouteChangeNotification object:nil queue:main usingBlock:^(NSNotification *note) { resume(0); }];
		[n addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:main usingBlock:^(NSNotification *note) { resume(0); }];
		[n addObserverForName:AVAudioSessionMediaServicesWereResetNotification object:nil queue:main
		           usingBlock:^(NSNotification *note) { resume(1); }];
	});
}

int spike_audio_start(const struct lxk_config *cfg, int token, uint32_t rate, uint32_t channels, int format) {
	@autoreleasepool {
		observe();
		cfg_log = cfg->log;
		int capture = token & 1;
		// without the sentence in Info.plist, asking for the microphone ends the app
		if (capture && ![NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"]) return -1;
		[lock lock];
		struct stream *s = &streams[capture];
		dispose(s);
		*s = (struct stream){.token = token, .rate = rate, .ch = channels, .format = format,
		                     .frame_bytes = channels * (format == LXK_AUDIO_S16 ? 2 : 4), .frames = rate / 200};
		int r = run_queue(capture);
		if (r) s->token = 0;
		[lock unlock];
		// asked only now that a guest opens capture; until the answer the stream records silence
		if (capture && AVAudioApplication.sharedInstance.recordPermission == AVAudioApplicationRecordPermissionUndetermined)
			[AVAudioApplication requestRecordPermissionWithCompletionHandler:^(BOOL granted) {
				if (granted) resume(0);
			}];
		return r;
	}
}

void spike_audio_stop(const struct lxk_config *cfg, int token) {
	(void)cfg;
	@autoreleasepool {
		observe();
		[lock lock];
		struct stream *s = &streams[token & 1];
		if (s->token == token) {
			dispose(s);
			s->token = 0;
			if (!streams[0].token && !streams[1].token && !keep)
				[AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
			else session();
		}
		[lock unlock];
	}
}

void spike_keep_running(int on) {
	@autoreleasepool {
		observe();
		[lock lock];
		keep = on;
		if (on) quiet_run();
		else {
			quiet_end();
			if (!streams[0].token && !streams[1].token)
				[AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
		}
		[lock unlock];
	}
}
