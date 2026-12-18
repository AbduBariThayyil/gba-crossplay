#import "EmulatorBridge.h"
#import <UIKit/UIKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>

#include "link_protocol.h"
#include "turbo_sync.h"

#include <mgba/core/core.h>
#include <mgba/core/interface.h>
#include <mgba/core/log.h>
#include <mgba/core/serialize.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/core/timing.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <zlib.h>

/* Keep mGBA's default stdout logger off the frame hot path. */
static void s_silent_mgba_log(struct mLogger* logger, int category,
                              enum mLogLevel level, const char* format, va_list args) {
    (void)logger;
    (void)category;
    (void)level;
    (void)format;
    (void)args;
}

static struct mLogger s_silent_mgba_logger = {
    .log = s_silent_mgba_log,
    .filter = NULL,
};

#define GBA_WIDTH  240
#define GBA_HEIGHT 160
#define AUDIO_RING_CAPACITY (32768)

@class EmulatorBridge;

struct IOSSSIODriver {
    struct GBASIODriver d;
    __unsafe_unretained EmulatorBridge* bridge;
};

struct IOSAVStream {
    struct mAVStream s;
    __unsafe_unretained EmulatorBridge* bridge;
};

@interface EmulatorBridge () {
@public
    struct mCore* _core;
    struct GBA* _gba;
    struct IOSSSIODriver _sioDriver;
    struct IOSAVStream _avStream;

    int _socketFd;
    int _listenFd;
    uint8_t _playerId;
    uint16_t _localSendData;
    uint32_t _transferCounter;

    GBATurboCoordinator _turbo;
    uint32_t _videoBuffers[2][GBA_WIDTH * GBA_HEIGHT];
    _Atomic int _frontVideoIdx;
    _Atomic uint32_t _touchKeys;
    _Atomic uint32_t _controllerKeys;
    uint32_t _spamKeys;
    uint32_t _spamTick;

    dispatch_queue_t _emuQueue;
    pthread_mutex_t _coreMutex;
    pthread_mutex_t _sendMutex;
    pthread_t _emuThread;
    BOOL _emuThreadActive;

    /* UDP Discovery Beacon (when hosting) */
    pthread_t _beaconThread;
    volatile bool _beaconRunning;
    uint16_t _hostPort;
    BOOL _isHost;

    /* AudioQueue PCM output */
    AudioQueueRef _audioQueue;
    AudioQueueBufferRef _audioBuffers[4];
    int16_t _audioRing[AUDIO_RING_CAPACITY * 2];
    volatile uint32_t _ringWrite;
    volatile uint32_t _ringRead;
    uint32_t _samplePollCounter;
    int16_t _lastSampleL;
    int16_t _lastSampleR;
    int32_t _turboAccL;
    int32_t _turboAccR;
    uint32_t _turboAccCount;

    /* Rewind Ring Buffer & Auto-Save */
    uint8_t** _rewindData;
    size_t* _rewindCompSize;
    size_t* _rewindRawSize;
    int _rewindMaxSlots;
    int _rewindIntervalFrames;
    int _rewindHead;
    int _rewindCount;
    uint32_t _rewindFrameTick;
    uint32_t _rewindPlaybackTick;
    BOOL _rewindActive;
    int _autoSaveIntervalSec;
    uint64_t _lastAutoSaveNs;
    uint64_t _lastRewindSnapNs;
    int _rewindSpeed; /* 1=0.5x, 2=1x, 3=2x, 4=4x, 5=8x */
    BOOL _resumeOnStart;
    BOOL _persistentRewind;
    NSString* _rwbPath;

    /* Frame Lockstep & Synced State Barrier */
    uint32_t _frameId;
    uint32_t _remoteFrameId;
    bool _peerReady;
    bool _localInSio;
    bool _peerInSio;
    uint64_t _lastHeartbeatNs;
    struct mTimingEvent _sioEvent;
    uint32_t _sioWaitingTransferId;
    uint16_t _sioPendingSiocnt;
    uint16_t _sioReplyData;
    bool _sioReplyReady;
    uint16_t _sioStartWord;        /* SIOMLT_SEND latched when the transfer starts */
    uint64_t _sioWaitDeadlineNs;   /* wall-clock bound for waiting on the peer reply */
    bool _sioActive;
    bool _inRunFrame;

    bool _stateAckReceived;
    bool _stateAckOk;
    uint8_t _stateAckKind;
    uint32_t _stateAckFrame;
    uint32_t _expectedStateAckFrame;
    uint8_t _expectedStateAckKind;
    bool _pendingSnapshotAck;
    bool _pauseAckReceived;
}
- (void)processNetworkPackets;
- (int)sendPacketType:(GBALinkPacketType)type payload:(const void*)payload length:(uint16_t)len;
- (void)sendFrameHeartbeat;
- (void)syncSIORegistersClearBusy:(BOOL)clearBusy;
- (void)resetSIOAfterUnlink;
- (bool)recvExpected:(const GBALinkHeader*)hdr out:(void*)out size:(size_t)outSz;
- (void)sendStateAckWithFrame:(uint32_t)frameId kind:(uint8_t)kind ok:(BOOL)ok;
- (bool)sendHostStateSnapshot;
- (bool)waitForStateAckMs:(int)timeoutMs;
- (void)finishSIOTransferCyclesLate:(uint32_t)cyclesLate;
- (void)pushAudioLeft:(int16_t)left right:(int16_t)right;
- (uint16_t)handleSIOWriteAddress:(uint32_t)address value:(uint16_t)value;
@end

static void s_av_post_audio(struct mAVStream* stream, int16_t left, int16_t right) {
    struct IOSAVStream* custom = (struct IOSAVStream*)stream;
    EmulatorBridge* b = custom ? custom->bridge : nil;
    if (!b) return;

    b->_samplePollCounter++;
    bool turboOn = gba_turbo_is_active(&b->_turbo);
    uint8_t mult = b->_turbo.multiplier;
    if (turboOn && ((mult >= 4 && mult <= 16) || mult == GBA_SPEED_MAX)) {
        b->_turboAccL = 0;
        b->_turboAccR = 0;
        b->_turboAccCount = 0;
        return;
    }

    int16_t outL = left;
    int16_t outR = right;
    if (turboOn && (mult == 2 || mult == 3)) {
        b->_turboAccL += left;
        b->_turboAccR += right;
        b->_turboAccCount++;
        if (b->_turboAccCount < mult) return;
        outL = (int16_t)(b->_turboAccL / (int32_t)b->_turboAccCount);
        outR = (int16_t)(b->_turboAccR / (int32_t)b->_turboAccCount);
        b->_turboAccL = 0;
        b->_turboAccR = 0;
        b->_turboAccCount = 0;
    } else {
        b->_turboAccL = 0;
        b->_turboAccR = 0;
        b->_turboAccCount = 0;
        if (!gba_turbo_audio_keep(&b->_turbo, b->_samplePollCounter)) return;
    }

    if ((b->_ringWrite - b->_ringRead) > 4096) return;

    int repeat = 1;
    if (turboOn && mult == GBA_SPEED_0_50X) repeat = 2;
    else if (turboOn && mult == GBA_SPEED_0_25X) repeat = 4;

    for (int i = 0; i < repeat; i++) {
        uint32_t w = b->_ringWrite;
        uint32_t r = b->_ringRead;
        if ((w - r) < AUDIO_RING_CAPACITY - 1) {
            uint32_t idx = (w % AUDIO_RING_CAPACITY) * 2;
            b->_audioRing[idx] = outL;
            b->_audioRing[idx + 1] = outR;
            b->_ringWrite = w + 1;
        }
    }
}

static void s_sio_finish_cb(struct mTiming* timing, void* context, uint32_t cyclesLate) {
    (void)timing;
    EmulatorBridge* bridge = (__bridge EmulatorBridge*)context;
    if (bridge) {
        [bridge finishSIOTransferCyclesLate:cyclesLate];
    }
}

static bool s_sio_driver_load(struct GBASIODriver* driver) {
    struct IOSSSIODriver* custom = (struct IOSSSIODriver*)driver;
    EmulatorBridge* b = custom ? custom->bridge : nil;
    if (!b) return false;
    /* GBASIOSetDriver() invokes load() immediately at registration (the mode
     * slot is still empty), before the game has enabled any SIO mode. Only
     * claim "in SIO" for a real switch into MULTI - otherwise both peers
     * advertise peer_in_sio from connect time and the Host's zero-freeze /
     * menu-isolation gating never works. mGBA sets sio->mode before load(). */
    if (b->_gba && b->_gba->sio.mode == SIO_MULTI) {
        b->_localInSio = true;
    }
    [b syncSIORegistersClearBusy:NO];
    if (b->_socketFd >= 0) [b sendFrameHeartbeat];
    return true;
}

static bool s_sio_driver_unload(struct GBASIODriver* driver) {
    struct IOSSSIODriver* custom = (struct IOSSSIODriver*)driver;
    EmulatorBridge* b = custom ? custom->bridge : nil;
    if (!b) return false;
    b->_localInSio = false;
    b->_sioActive = false;
    b->_sioWaitingTransferId = 0;
    b->_sioReplyReady = false;
    if (b->_gba && mTimingIsScheduled(&b->_gba->timing, &b->_sioEvent)) {
        mTimingDeschedule(&b->_gba->timing, &b->_sioEvent);
    }
    if (b->_socketFd >= 0) [b sendFrameHeartbeat];
    return true;
}

static uint16_t s_sio_write_register(struct GBASIODriver* driver, uint32_t address, uint16_t value) {
    struct IOSSSIODriver* custom = (struct IOSSSIODriver*)driver;
    if (!custom || !custom->bridge) return value;
    return [custom->bridge handleSIOWriteAddress:address value:value];
}

static void s_audio_queue_cb(void* userdata, AudioQueueRef aq, AudioQueueBufferRef buf) {
    EmulatorBridge* bridge = (__bridge EmulatorBridge*)userdata;
    int16_t* dst = (int16_t*)buf->mAudioData;
    uint32_t frames = buf->mAudioDataBytesCapacity / (sizeof(int16_t) * 2);

    for (uint32_t i = 0; i < frames; i++) {
        uint32_t r = bridge->_ringRead;
        uint32_t w = bridge->_ringWrite;
        if (r != w) {
            uint32_t idx = (r % AUDIO_RING_CAPACITY) * 2;
            int16_t l = bridge->_audioRing[idx];
            int16_t rS = bridge->_audioRing[idx + 1];
            dst[i * 2] = l;
            dst[i * 2 + 1] = rS;
            bridge->_lastSampleL = l;
            bridge->_lastSampleR = rS;
            bridge->_ringRead = r + 1;
        } else {
            bridge->_lastSampleL = (int16_t)(bridge->_lastSampleL * 0.98f);
            bridge->_lastSampleR = (int16_t)(bridge->_lastSampleR * 0.98f);
            dst[i * 2] = bridge->_lastSampleL;
            dst[i * 2 + 1] = bridge->_lastSampleR;
        }
    }
    buf->mAudioDataByteSize = frames * sizeof(int16_t) * 2;
    AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}

static void s_turbo_callback(bool is_active, uint8_t multiplier, void* userdata) {
    EmulatorBridge* emuBridge = (__bridge EmulatorBridge*)userdata;
    if (emuBridge && emuBridge.delegate) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [emuBridge.delegate emulatorDidUpdateTurboState:is_active multiplier:multiplier];
        });
    }
}

static void* s_beacon_worker(void* arg) {
    EmulatorBridge* bridge = (__bridge EmulatorBridge*)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;

    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(GBA_DISCOVERY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    NSString* deviceName = [[UIDevice currentDevice] name] ?: @"iPad";
    NSString* cleanName = [deviceName stringByReplacingOccurrencesOfString:@":" withString:@"-"];

    while (bridge->_beaconRunning) {
        NSString* cleanTitle = [bridge.gameTitle stringByReplacingOccurrencesOfString:@":" withString:@"-"];
        NSString* msg = [NSString stringWithFormat:@"GBALINK:HOST:%@:%@:%u", cleanName, cleanTitle, bridge->_hostPort];
        const char* cstr = [msg UTF8String];
        sendto(fd, cstr, strlen(cstr), 0, (struct sockaddr*)&addr, sizeof(addr));
        usleep(1000000);
    }

    close(fd);
    return NULL;
}

@implementation EmulatorBridge

+ (instancetype)shared {
    static EmulatorBridge* s_instance = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        s_instance = [[EmulatorBridge alloc] init];
    });
    return s_instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _core = NULL;
        _gba = NULL;
        _socketFd = -1;
        _listenFd = -1;
        _playerId = 0;
        _isRunning = NO;
        _isPaused = NO;
        _isConnected = NO;
        _linkMode = GBALinkModeSinglePlayer;
        _isHost = NO;
        _gameTitle = @"GBA";
        _romPath = @"";
        _autoSaveIntervalSec = 5;
        _rewindSpeed = 2;
        _resumeOnStart = YES;
        _persistentRewind = NO;
        _emuQueue = dispatch_queue_create("cc.daudau.gba.crossplay.emu", DISPATCH_QUEUE_SERIAL);
        pthread_mutexattr_t coreAttr;
        pthread_mutexattr_init(&coreAttr);
        pthread_mutexattr_settype(&coreAttr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&_coreMutex, &coreAttr);
        pthread_mutexattr_destroy(&coreAttr);
        pthread_mutex_init(&_sendMutex, NULL);
        atomic_store(&_frontVideoIdx, 0);

        gba_turbo_init(&_turbo, 0, 3);
        gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);
        [self configureRewindMinutes:10 intervalFrames:10];
        [self setupAudio];
    }
    return self;
}

- (BOOL)isHost {
    return _linkMode == GBALinkModeHosting || (_linkMode == GBALinkModeConnected && _playerId == 0);
}

- (void)dealloc {
    [self stopEmulation];
    [self teardownCore];
    [self freeRewindRing];
    pthread_mutex_destroy(&_coreMutex);
    pthread_mutex_destroy(&_sendMutex);
    if (_audioQueue) {
        AudioQueueStop(_audioQueue, true);
        AudioQueueDispose(_audioQueue, true);
        _audioQueue = NULL;
    }
}

- (void)setupAudio {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    [session setCategory:AVAudioSessionCategoryPlayback error:nil];
    [session setActive:YES error:nil];

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = 32768.0;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mBytesPerPacket = 4;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 4;
    fmt.mChannelsPerFrame = 2;
    fmt.mBitsPerChannel = 16;

    if (AudioQueueNewOutput(&fmt, s_audio_queue_cb, (__bridge void*)self, NULL, NULL, 0, &_audioQueue) == noErr) {
        for (int i = 0; i < 4; i++) {
            AudioQueueAllocateBuffer(_audioQueue, 512 * 4, &_audioBuffers[i]);
            memset(_audioBuffers[i]->mAudioData, 0, 512 * 4);
            _audioBuffers[i]->mAudioDataByteSize = 512 * 4;
            AudioQueueEnqueueBuffer(_audioQueue, _audioBuffers[i], 0, NULL);
        }
        AudioQueueStart(_audioQueue, NULL);
    }
}

- (void)pushAudioLeft:(int16_t)left right:(int16_t)right {
    _samplePollCounter++;
    bool turboOn = gba_turbo_is_active(&_turbo);
    uint8_t mult = _turbo.multiplier;
    int16_t outL = left;
    int16_t outR = right;
    if (!gba_turbo_audio_keep(&_turbo, _samplePollCounter)) return;

    int repeat = 1;
    if (turboOn && mult == GBA_SPEED_0_50X) repeat = 2;
    else if (turboOn && mult == GBA_SPEED_0_25X) repeat = 4;

    /* Prevent excessive latency buildup without clearing/chopping the ring */
    if ((_ringWrite - _ringRead) > 4096) {
        return;
    }

    for (int i = 0; i < repeat; i++) {
        uint32_t w = _ringWrite;
        uint32_t r = _ringRead;
        if ((w - r) < AUDIO_RING_CAPACITY - 1) {
            uint32_t idx = (w % AUDIO_RING_CAPACITY) * 2;
            _audioRing[idx] = outL;
            _audioRing[idx + 1] = outR;
            _ringWrite = w + 1;
        }
    }
}

- (void)syncSIORegistersClearBusy:(BOOL)clearBusy {
    if (!_gba) return;
    uint16_t siocnt = _gba->sio.siocnt;
    if ((siocnt & 0x3000) == 0 && (_gba->memory.io[REG_SIOCNT >> 1] & 0x3000) != 0) {
        siocnt = _gba->memory.io[REG_SIOCNT >> 1];
    }
    siocnt = (siocnt & ~0x003C) | ((_playerId & 0x03) << 4);
    if (_socketFd >= 0) {
        siocnt |= 0x0008;
        if (_playerId != 0) siocnt |= 0x0004;
    }
    if (clearBusy) siocnt &= ~0x00C0;
    _gba->sio.siocnt = siocnt;
    _gba->memory.io[REG_SIOCNT >> 1] = siocnt;
}

/* Leave the SIO unit idle/unlinked: BUSY/IRQ clear, ready high, timer
 * cancelled. Otherwise a game disconnected mid-transfer waits forever. */
- (void)resetSIOAfterUnlink {
    if (!_gba) return;
    if (mTimingIsScheduled(&_gba->timing, &_sioEvent)) {
        mTimingDeschedule(&_gba->timing, &_sioEvent);
    }
    uint16_t cnt = _gba->sio.siocnt;
    if ((cnt & 0x3000) == 0 && (_gba->memory.io[REG_SIOCNT >> 1] & 0x3000) != 0) {
        cnt = _gba->memory.io[REG_SIOCNT >> 1];
    }
    cnt &= ~0x00F4; /* BUSY (0x80), IRQ (0x40), slave/ID bits (0x34) */
    cnt |= 0x0008;
    _gba->sio.siocnt = cnt;
    _gba->memory.io[REG_SIOCNT >> 1] = cnt;
    _gba->sio.rcnt |= 1;
    _gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
    _gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
    _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
    _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
}

- (bool)recvExpected:(const GBALinkHeader*)hdr out:(void*)out size:(size_t)outSz {
    if (!hdr || !out || _socketFd < 0) return false;
    int r = gba_link_recv_payload(_socketFd, hdr, out, outSz);
    if (r == (int)outSz) return true;
    if (r == -1 || (r == 0 && hdr->length > 0)) {
        [self disconnect];
    }
    return false;
}

- (void)sendStateAckWithFrame:(uint32_t)frameId kind:(uint8_t)kind ok:(BOOL)ok {
    if (_socketFd < 0) return;
    GBAPacketStateAck ack = { .frame_id = frameId, .kind = kind, .ok = ok ? 1 : 0, .pad = 0 };
    [self sendPacketType:PKT_STATE_ACK payload:&ack length:sizeof(ack)];
}

/* Full compressed Host snapshot sent on join so a mid-game Guest starts from
 * the exact current game state instead of a fresh boot. */
- (bool)sendHostStateSnapshot {
    if (!_core || _socketFd < 0) return false;
    struct VFile* mem = VFileMemChunk(NULL, 0);
    if (!mem) return false;
    uint8_t* raw = NULL;
    uint8_t* comp = NULL;
    bool ok = false;
    if (mCoreSaveStateNamed(_core, mem, 0)) {
        size_t rawLen = mem->size(mem);
        if (rawLen > 0 && rawLen <= GBA_LINK_MAX_STATE_SIZE) {
            raw = (uint8_t*)malloc(rawLen);
            if (raw) {
                mem->seek(mem, 0, SEEK_SET);
                if (mem->read(mem, raw, rawLen) == (ssize_t)rawLen) {
                    uLongf compLen = compressBound((uLong)rawLen);
                    if (compLen <= GBA_LINK_MAX_STATE_SIZE) {
                        comp = (uint8_t*)malloc((size_t)compLen);
                        if (comp && compress2(comp, &compLen, raw, (uLong)rawLen, Z_BEST_SPEED) == Z_OK) {
                            GBAPacketSaveState meta;
                            memset(&meta, 0, sizeof(meta));
                            meta.slot = 1;
                            meta.crc32 = gba_link_crc32(comp, (size_t)compLen);
                            meta.data_size = (uint32_t)compLen;
                            meta.raw_size = (uint32_t)rawLen;
                            meta.frame_id = _frameId;
                            meta.transfer_counter = _transferCounter;
                            _pendingSnapshotAck = true;
                            pthread_mutex_lock(&_sendMutex);
                            int sr = gba_link_send_state_blob(_socketFd, PKT_SAVE_STATE, 0,
                                                             &meta, sizeof(meta), comp, (size_t)compLen);
                            pthread_mutex_unlock(&_sendMutex);
                            if (sr == 0) {
                                ok = true;
                            } else {
                                _pendingSnapshotAck = false;
                            }
                        }
                    }
                }
            }
        }
    }
    free(raw);
    free(comp);
    mem->close(mem);
    return ok;
}

- (void)saveRewindBufferToDisk {
    if (!_rwbPath.length) return;
    const char* path = [_rwbPath UTF8String];
    if (!_rewindData || _rewindMaxSlots <= 0 || _rewindCount <= 0) {
        unlink(path);
        return;
    }
    NSString* tmpPath = [_rwbPath stringByAppendingString:@".tmp"];
    FILE* fp = fopen([tmpPath UTF8String], "wb");
    if (!fp) return;

    uint32_t hdr[3] = { 0x31425752u, (uint32_t)_rewindCount, (uint32_t)_rewindIntervalFrames };
    BOOL ok = fwrite(hdr, sizeof(hdr), 1, fp) == 1;
    int start = (_rewindHead - _rewindCount + _rewindMaxSlots) % _rewindMaxSlots;
    for (int i = 0; ok && i < _rewindCount; i++) {
        int idx = (start + i) % _rewindMaxSlots;
        uint32_t meta[2] = { (uint32_t)_rewindCompSize[idx], (uint32_t)_rewindRawSize[idx] };
        if (fwrite(meta, sizeof(meta), 1, fp) != 1) { ok = NO; break; }
        if (_rewindCompSize[idx] > 0 && _rewindData[idx] && fwrite(_rewindData[idx], 1, _rewindCompSize[idx], fp) != _rewindCompSize[idx]) {
            ok = NO; break;
        }
    }
    fclose(fp);
    if (ok) rename([tmpPath UTF8String], path);
    else unlink([tmpPath UTF8String]);
}

- (void)loadRewindBufferFromDisk {
    if (!_rwbPath.length || !_rewindData || _rewindMaxSlots <= 0) return;
    FILE* fp = fopen([_rwbPath UTF8String], "rb");
    if (!fp) return;
    uint32_t hdr[3] = {0};
    if (fread(hdr, sizeof(hdr), 1, fp) != 1 || hdr[0] != 0x31425752u || hdr[1] == 0 || hdr[1] > 10800u) {
        fclose(fp);
        return;
    }
    for (int i = 0; i < _rewindMaxSlots; i++) {
        free(_rewindData[i]);
        _rewindData[i] = NULL;
        _rewindCompSize[i] = 0;
        _rewindRawSize[i] = 0;
    }
    _rewindHead = 0;
    _rewindCount = 0;
    for (uint32_t i = 0; i < hdr[1]; i++) {
        uint32_t meta[2] = {0};
        if (fread(meta, sizeof(meta), 1, fp) != 1) break;
        if (meta[0] == 0 || meta[0] > 4u * 1024u * 1024u || meta[1] == 0 || meta[1] > 8u * 1024u * 1024u) break;
        uint8_t* buf = (uint8_t*)malloc(meta[0]);
        if (!buf || fread(buf, 1, meta[0], fp) != meta[0]) { free(buf); break; }
        int idx = _rewindHead;
        free(_rewindData[idx]);
        _rewindData[idx] = buf;
        _rewindCompSize[idx] = meta[0];
        _rewindRawSize[idx] = meta[1];
        _rewindHead = (idx + 1) % _rewindMaxSlots;
        if (_rewindCount < _rewindMaxSlots) _rewindCount++;
    }
    fclose(fp);
}

- (void)teardownCore {
    [self flushSave];
    if (_core && _socketFd < 0) {
        if (_resumeOnStart) mCoreSaveState(_core, 0, 0);
        if (_persistentRewind) [self saveRewindBufferToDisk];
    }
    if (_gba) {
        if (mTimingIsScheduled(&_gba->timing, &_sioEvent)) {
            mTimingDeschedule(&_gba->timing, &_sioEvent);
        }
        GBASIOSetDriver(&_gba->sio, NULL, SIO_MULTI);
        _gba = NULL;
    }
    if (_core) {
        _core->unloadROM(_core);
        _core->deinit(_core);
        _core = NULL;
    }
}

- (BOOL)loadROMAtPath:(NSString*)romPath {
    if (![[NSFileManager defaultManager] fileExistsAtPath:romPath]) {
        return NO;
    }

    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        [self teardownCore];

        const char* cPath = [romPath UTF8String];
        struct mCore* core = mCoreFind(cPath);
        if (!core) { pthread_mutex_unlock(&_coreMutex); return; }

        mLogSetDefaultLogger(&s_silent_mgba_logger);
        mCoreInitConfig(core, "mgba");
        if (!core->init(core)) {
            core->deinit(core);
            pthread_mutex_unlock(&_coreMutex);
            return;
        }
        core->setAudioBufferSize(core, 512);
        int backIdx = 1 - atomic_load_explicit(&_frontVideoIdx, memory_order_relaxed);
        core->setVideoBuffer(core, (color_t*)_videoBuffers[backIdx], GBA_WIDTH);
        if (!mCoreLoadFile(core, cPath)) {
            core->deinit(core);
            pthread_mutex_unlock(&_coreMutex);
            return;
        }

        mCoreAutoloadSave(core);
        core->reset(core);

        memset(&_avStream, 0, sizeof(_avStream));
        _avStream.bridge = self;
        _avStream.s.postAudioFrame = s_av_post_audio;
        core->setAVStream(core, &_avStream.s);

        _core = core;
        _gba = (struct GBA*)core->board;
        if (_gba) {
            memset(&_sioDriver, 0, sizeof(_sioDriver));
            _sioDriver.bridge = self;
            _sioDriver.d.load = s_sio_driver_load;
            _sioDriver.d.unload = s_sio_driver_unload;
            _sioDriver.d.writeRegister = s_sio_write_register;
            memset(&_sioEvent, 0, sizeof(_sioEvent));
            _sioEvent.context = (__bridge void*)self;
            _sioEvent.callback = s_sio_finish_cb;
            _sioEvent.name = "LinkBoy SIO";
            GBASIOSetDriver(&_gba->sio, &_sioDriver.d, SIO_MULTI);

            _gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
            _gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
            _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
            _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
        }

        char titleBuf[16] = {0};
        core->getGameTitle(core, titleBuf);
        _gameTitle = titleBuf[0] ? [NSString stringWithUTF8String:titleBuf] : [[romPath lastPathComponent] stringByDeletingPathExtension];
        _romPath = [romPath copy];
        NSString* docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: NSTemporaryDirectory();
        NSString* statesDir = [docs stringByAppendingPathComponent:@"States"];
        [[NSFileManager defaultManager] createDirectoryAtPath:statesDir withIntermediateDirectories:YES attributes:nil error:nil];
        _rwbPath = [statesDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.rwb", [romPath lastPathComponent]]];

        if (_resumeOnStart) {
            mCoreLoadState(core, 0, 0);
        }
        if (_persistentRewind) {
            [self loadRewindBufferFromDisk];
        }
        ok = YES;
        pthread_mutex_unlock(&_coreMutex);
    });

    return ok;
}

- (void)stopBeacon {
    if (_beaconRunning) {
        _beaconRunning = false;
        pthread_join(_beaconThread, NULL);
    }
}

- (BOOL)startHostingOnPort:(uint16_t)port {
    [self disconnect];

    uint16_t bindPort = port ? port : GBA_LINK_DEFAULT_PORT;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return NO;

    int reuse = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(bindPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 1) != 0) {
        close(lfd);
        return NO;
    }

    int flags = fcntl(lfd, F_GETFL, 0);
    fcntl(lfd, F_SETFL, flags | O_NONBLOCK);

    _listenFd = lfd;
    _hostPort = bindPort;
    _playerId = 0;
    _linkMode = GBALinkModeHosting;
    _isHost = YES;
    gba_turbo_init(&_turbo, 0, _turbo.multiplier);
    gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);

    _beaconRunning = true;
    pthread_create(&_beaconThread, NULL, s_beacon_worker, (__bridge void*)self);
    return YES;
}

- (BOOL)connectToHost:(NSString*)hostAddress port:(uint16_t)port {
    [self disconnect];

    NSString* trimmed = [hostAddress stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSRange pct = [trimmed rangeOfString:@"%"];
    if (pct.location != NSNotFound) {
        trimmed = [trimmed substringToIndex:pct.location];
    }
    if (!trimmed.length) return NO;

    char portStr[16];
    snprintf(portStr, sizeof(portStr), "%u", port ? port : GBA_LINK_DEFAULT_PORT);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo([trimmed UTF8String], portStr, &hints, &res) != 0 || !res) {
        return NO;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return NO;
    }

    gba_link_configure_socket(fd);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return NO;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, 3000);
        } while (pr < 0 && errno == EINTR);
        int soerr = 0;
        socklen_t soerr_len = sizeof(soerr);
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &soerr_len) != 0 || soerr != 0) {
            close(fd);
            return NO;
        }
    }

    pthread_mutex_lock(&_coreMutex);
    _socketFd = fd;
    _isPaused = NO;
    _playerId = 1;
    _transferCounter = 0;
    _frameId = 0;
    _remoteFrameId = 0;
    _peerReady = false;
    _localInSio = false;
    _peerInSio = false;
    _sioWaitingTransferId = 0;
    _sioPendingSiocnt = 0;
    _sioReplyReady = false;
    _sioStartWord = 0xFFFF;
    _sioWaitDeadlineNs = 0;
    _sioActive = false;
    _lastHeartbeatNs = 0;
    _stateAckReceived = false;
    _stateAckOk = false;
    _pendingSnapshotAck = false;
    _pauseAckReceived = false;
    _isConnected = YES;
    _linkMode = GBALinkModeConnected;
    _isHost = NO;
    gba_turbo_init(&_turbo, 1, _turbo.multiplier);
    gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);

    [self syncSIORegistersClearBusy:YES];
    pthread_mutex_unlock(&_coreMutex);

    GBAPacketHandshake hs;
    memset(&hs, 0, sizeof(hs));
    strncpy(hs.game_title, [_gameTitle UTF8String], sizeof(hs.game_title) - 1);
    hs.requested_slot = 1;
    hs.protocol_version = 2;
    [self sendPacketType:PKT_HANDSHAKE payload:&hs length:sizeof(hs)];

    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate emulatorDidConnectPeer:trimmed];
    });
    return YES;
}

- (int)sendPacketType:(GBALinkPacketType)type payload:(const void*)payload length:(uint16_t)len {
    pthread_mutex_lock(&_sendMutex);
    int rc = (_socketFd >= 0) ? gba_link_send_packet(_socketFd, type, _playerId, payload, len) : -1;
    pthread_mutex_unlock(&_sendMutex);
    return rc;
}

- (void)disconnect {
    [self stopBeacon];
    pthread_mutex_lock(&_coreMutex);
    if (_listenFd >= 0) {
        close(_listenFd);
        _listenFd = -1;
    }
    pthread_mutex_lock(&_sendMutex);
    if (_socketFd >= 0) {
        gba_link_send_packet(_socketFd, PKT_DISCONNECT, _playerId, NULL, 0);
        close(_socketFd);
        _socketFd = -1;
    }
    pthread_mutex_unlock(&_sendMutex);
    _playerId = 0;
    _transferCounter = 0;
    _frameId = 0;
    _remoteFrameId = 0;
    _peerReady = false;
    _localInSio = false;
    _peerInSio = false;
    _sioWaitingTransferId = 0;
    _sioReplyReady = false;
    _sioStartWord = 0xFFFF;
    _sioWaitDeadlineNs = 0;
    _sioActive = false;
    _isPaused = NO;
    _stateAckReceived = false;
    _stateAckOk = false;
    _pendingSnapshotAck = false;
    _pauseAckReceived = false;
    gba_turbo_init(&_turbo, 0, _turbo.multiplier);
    gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);
    [self resetSIOAfterUnlink];
    _isConnected = NO;
    _linkMode = GBALinkModeSinglePlayer;
    _isHost = NO;
    pthread_mutex_unlock(&_coreMutex);

    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate emulatorDidDisconnect];
    });
}

- (BOOL)isHostOrSinglePlayer {
    return !(_linkMode == GBALinkModeConnected && _playerId != 0);
}

- (bool)waitForPauseAckMs:(int)timeoutMs {
    if (_socketFd < 0 || _playerId != 0) return true;
    _pauseAckReceived = false;
    for (int i = 0; i < timeoutMs && !_pauseAckReceived && _socketFd >= 0; i++) {
        [self processNetworkPackets];
        if (_pauseAckReceived || _socketFd < 0) break;
        struct pollfd pfd = { .fd = _socketFd, .events = POLLIN, .revents = 0 };
        poll(&pfd, 1, 1);
    }
    return _pauseAckReceived;
}

- (bool)waitForStateAckMs:(int)timeoutMs {
    if (_socketFd < 0 || _playerId != 0) return true;
    _stateAckReceived = false;
    _stateAckOk = false;
    for (int i = 0; i < timeoutMs && !_stateAckReceived && _socketFd >= 0; i++) {
        [self processNetworkPackets];
        if (_stateAckReceived || _socketFd < 0) break;
        struct pollfd pfd = { .fd = _socketFd, .events = POLLIN, .revents = 0 };
        poll(&pfd, 1, 1);
    }
    return _stateAckReceived;
}

- (BOOL)syncStateInternalSlot:(int)slot isLoad:(BOOL)isLoad targetSlot:(int)saveTarget {
    if (!_core || slot < 1 || slot > 9) return NO;
    if (_socketFd >= 0 && _playerId != 0) return NO; /* Host only in link mode */

    if (_socketFd < 0) {
        return isLoad ? (mCoreLoadState(_core, saveTarget, 0) ? YES : NO)
                      : (mCoreSaveState(_core, saveTarget, 0) ? YES : NO);
    }

    BOOL wasPaused = _isPaused;
    _isPaused = YES;
    GBAPacketPauseSync pausePkt = { .is_paused = 1, .frame_id = _frameId };
    if ([self sendPacketType:PKT_PAUSE_SYNC payload:&pausePkt length:sizeof(pausePkt)] < 0) {
        [self disconnect];
        return NO;
    }
    [self waitForPauseAckMs:120];

    BOOL ok = YES;
    if (isLoad) {
        ok = mCoreLoadState(_core, saveTarget, 0) ? YES : NO;
        if (ok) {
            _transferCounter = 0;
            [self syncSIORegistersClearBusy:YES];
            _ringRead = _ringWrite;
        }
    } else {
        ok = mCoreSaveState(_core, saveTarget, 0) ? YES : NO;
    }

    bool transportOk = true;
    if (ok && _socketFd >= 0) {
        GBALinkPacketType ptype = isLoad ? PKT_LOAD_STATE : PKT_SAVE_STATE;
        GBAPacketSaveState pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.slot = (uint32_t)saveTarget;
        pkt.frame_id = _frameId;
        pkt.transfer_counter = _transferCounter;
        _expectedStateAckFrame = _frameId;
        _expectedStateAckKind = isLoad ? 1 : 0;
        _stateAckOk = false;
        if ([self sendPacketType:ptype payload:&pkt length:sizeof(pkt)] < 0) {
            transportOk = false;
        } else {
            bool acked = [self waitForStateAckMs:500];
            if (!acked || !_stateAckOk) transportOk = false;
        }
    }
    if (!transportOk) {
        [self disconnect];
        return NO;
    }

    if (isLoad && ok) {
        _remoteFrameId = _frameId;
        _core->runFrame(_core);
    }
    _isPaused = wasPaused;
    if (!wasPaused && _socketFd >= 0) {
        GBAPacketPauseSync resumePkt = { .is_paused = 0, .frame_id = _frameId };
        if ([self sendPacketType:PKT_PAUSE_SYNC payload:&resumePkt length:sizeof(resumePkt)] >= 0) {
            [self waitForPauseAckMs:120];
        }
    }
    return ok;
}

- (void)saveStateSlotAsync:(int)slot completion:(void (^)(BOOL ok))completion {
    if (![self isHostOrSinglePlayer] || slot < 1 || slot > 9) {
        if (completion) completion(NO);
        return;
    }
    dispatch_async(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        BOOL ok = [self syncStateInternalSlot:slot isLoad:NO targetSlot:slot];
        pthread_mutex_unlock(&_coreMutex);
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(ok); });
    });
}

- (void)loadStateSlotAsync:(int)slot completion:(void (^)(BOOL ok))completion {
    if (![self isHostOrSinglePlayer] || slot < 1 || slot > 9) {
        if (completion) completion(NO);
        return;
    }
    dispatch_async(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        BOOL ok = [self syncStateInternalSlot:slot isLoad:YES targetSlot:slot];
        pthread_mutex_unlock(&_coreMutex);
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(ok); });
    });
}

- (void)saveMultiplayerStateSlotAsync:(int)slot completion:(void (^)(BOOL ok))completion {
    if (![self isHost] || slot < 1 || slot > 9) {
        if (completion) completion(NO);
        return;
    }
    dispatch_async(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        BOOL ok = [self syncStateInternalSlot:slot isLoad:NO targetSlot:slot + 9];
        pthread_mutex_unlock(&_coreMutex);
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(ok); });
    });
}

- (void)loadMultiplayerStateSlotAsync:(int)slot completion:(void (^)(BOOL ok))completion {
    if (![self isHost] || slot < 1 || slot > 9) {
        if (completion) completion(NO);
        return;
    }
    dispatch_async(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        BOOL ok = [self syncStateInternalSlot:slot isLoad:YES targetSlot:slot + 9];
        pthread_mutex_unlock(&_coreMutex);
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(ok); });
    });
}

- (BOOL)saveStateSlot:(int)slot {
    if (![self isHostOrSinglePlayer] || slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        ok = [self syncStateInternalSlot:slot isLoad:NO targetSlot:slot];
        pthread_mutex_unlock(&_coreMutex);
    });
    return ok;
}

- (BOOL)loadStateSlot:(int)slot {
    if (![self isHostOrSinglePlayer] || slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        ok = [self syncStateInternalSlot:slot isLoad:YES targetSlot:slot];
        pthread_mutex_unlock(&_coreMutex);
    });
    return ok;
}

/* Multiplayer Save/Load - Host only, uses dedicated slots 10-18 */
- (BOOL)saveMultiplayerStateSlot:(int)slot {
    if (![self isHost] || slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        ok = [self syncStateInternalSlot:slot isLoad:NO targetSlot:slot + 9];
        pthread_mutex_unlock(&_coreMutex);
    });
    return ok;
}

- (BOOL)loadMultiplayerStateSlot:(int)slot {
    if (![self isHost] || slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        ok = [self syncStateInternalSlot:slot isLoad:YES targetSlot:slot + 9];
        pthread_mutex_unlock(&_coreMutex);
    });
    return ok;
}

- (void)setKeys:(uint32_t)keysBitmask {
    atomic_store_explicit(&_touchKeys, keysBitmask, memory_order_release);
}

- (void)setControllerKeys:(uint32_t)keysBitmask {
    atomic_store_explicit(&_controllerKeys, keysBitmask, memory_order_release);
}

- (void)setSpamKeys:(uint32_t)spamBitmask {
    _spamKeys = spamBitmask;
}

- (void)setPaused:(BOOL)paused {
    if (_isPaused == paused) return;
    _isPaused = paused;

    /* Broadcast pause state to guest to prevent desync */
    if (_socketFd >= 0 && _playerId == 0) {
        GBAPacketPauseSync pkt = { .is_paused = paused ? 1 : 0, .frame_id = _frameId };
        [self sendPacketType:PKT_PAUSE_SYNC payload:&pkt length:sizeof(pkt)];
    }
}

- (void)setTurboActive:(BOOL)active {
    if (![self isHostOrSinglePlayer]) return;
    if (gba_turbo_set_local(&_turbo, active)) {
        if (_socketFd >= 0) {
            GBAPacketTurbo pkt;
            pkt.is_turbo = active ? 1 : 0;
            pkt.multiplier = _turbo.multiplier;
            pkt.sender_id = _playerId;
            [self sendPacketType:PKT_TURBO_STATE payload:&pkt length:sizeof(pkt)];
        }
    }
}

- (void)setTurboMultiplier:(uint8_t)multiplier {
    if (![self isHostOrSinglePlayer]) return;
    gba_turbo_set_multiplier(&_turbo, multiplier);
}

- (void)setRewindActive:(BOOL)active {
    if (_linkMode == GBALinkModeConnected) {
        _rewindActive = NO;
        return;
    }
    _rewindActive = active;
}

- (void)freeRewindRing {
    if (_rewindData) {
        for (int i = 0; i < _rewindMaxSlots; i++) {
            free(_rewindData[i]);
        }
        free(_rewindData);
        _rewindData = NULL;
    }
    free(_rewindCompSize); _rewindCompSize = NULL;
    free(_rewindRawSize);  _rewindRawSize = NULL;
    _rewindMaxSlots = 0;
    _rewindHead = 0;
    _rewindCount = 0;
}

- (void)configureRewindMinutes:(int)minutes intervalFrames:(int)intervalFrames {
    dispatch_async(_emuQueue, ^{
        [self freeRewindRing];
        if (minutes <= 0) {
            self->_rewindIntervalFrames = 10;
            return;
        }
        int step = (intervalFrames < 1) ? 10 : intervalFrames;
        int slots = (minutes * 60 * 60) / step;
        if (slots < 60) slots = 60;
        if (slots > 10800) slots = 10800;
        self->_rewindData = calloc((size_t)slots, sizeof(uint8_t*));
        self->_rewindCompSize = calloc((size_t)slots, sizeof(size_t));
        self->_rewindRawSize = calloc((size_t)slots, sizeof(size_t));
        if (self->_rewindData && self->_rewindCompSize && self->_rewindRawSize) {
            self->_rewindMaxSlots = slots;
            self->_rewindIntervalFrames = step;
        } else {
            [self freeRewindRing];
        }
    });
}

- (void)setAutoSaveIntervalSec:(int)seconds {
    _autoSaveIntervalSec = seconds;
}

- (void)setRewindSpeed:(int)speed {
    if (speed < 1) speed = 1;
    if (speed > 5) speed = 5;
    _rewindSpeed = speed;
}

- (void)setPersistenceResumeOnStart:(BOOL)resumeOnStart persistentRewind:(BOOL)persistentRewind {
    _resumeOnStart = resumeOnStart;
    _persistentRewind = persistentRewind;
}

- (void)savePersistenceSnapshotAsync {
    dispatch_async(_emuQueue, ^{
        pthread_mutex_lock(&_coreMutex);
        [self flushSave];
        if (_core && _socketFd < 0) {
            if (_resumeOnStart) mCoreSaveState(_core, 0, 0);
            if (_persistentRewind) [self saveRewindBufferToDisk];
        }
        pthread_mutex_unlock(&_coreMutex);
    });
}

- (void)flushSave {
    if (!_gba || !_gba->memory.savedata.vf) return;
    struct VFile* vf = _gba->memory.savedata.vf;
    if (vf->sync) {
        vf->sync(vf, NULL, 0);
    }
}

- (void)captureRewindSnapshot {
    if (!_core || !_rewindData || _rewindMaxSlots <= 0) return;
    struct VFile* vf = VFileMemChunk(NULL, 0);
    if (!vf) return;
    if (mCoreSaveStateNamed(_core, vf, 0)) {
        size_t sz = vf->size(vf);
        if (sz > 0) {
            uint8_t* raw = (uint8_t*)malloc(sz);
            if (raw) {
                vf->seek(vf, 0, SEEK_SET);
                if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                    uLongf compBound = compressBound((uLong)sz);
                    uint8_t* comp = (uint8_t*)malloc(compBound);
                    if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                        uint8_t* shrunk = (uint8_t*)realloc(comp, compBound);
                        int idx = _rewindHead;
                        free(_rewindData[idx]);
                        _rewindData[idx] = shrunk ? shrunk : comp;
                        _rewindCompSize[idx] = (size_t)compBound;
                        _rewindRawSize[idx] = sz;
                        _rewindHead = (idx + 1) % _rewindMaxSlots;
                        if (_rewindCount < _rewindMaxSlots) _rewindCount++;
                    } else {
                        free(comp);
                    }
                }
                free(raw);
            }
        }
    }
    vf->close(vf);
}

- (BOOL)rewindStep {
    if (!_core || !_rewindData || _rewindMaxSlots <= 0 || _rewindCount <= 0) return NO;
    _rewindHead = (_rewindHead - 1 + _rewindMaxSlots) % _rewindMaxSlots;
    _rewindCount--;
    int idx = _rewindHead;

    uint8_t* comp = _rewindData[idx];
    size_t compSz = _rewindCompSize[idx];
    size_t rawSz = _rewindRawSize[idx];
    _rewindData[idx] = NULL;
    _rewindCompSize[idx] = 0;
    _rewindRawSize[idx] = 0;

    if (!comp || compSz == 0 || rawSz == 0) {
        free(comp);
        return NO;
    }

    uint8_t* raw = (uint8_t*)malloc(rawSz);
    BOOL ok = NO;
    uLongf destLen = (uLongf)rawSz;
    if (raw && uncompress(raw, &destLen, comp, (uLong)compSz) == Z_OK) {
        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
        if (vf) {
            ok = mCoreLoadStateNamed(_core, vf, 0);
            vf->close(vf);
        }
    }
    free(raw);
    free(comp);

    if (ok) {
        _ringRead = _ringWrite;
        _core->runFrame(_core);
    }
    return ok;
}

- (BOOL)isTurboActive {
    return gba_turbo_is_active(&_turbo);
}

- (BOOL)isRewinding {
    return _rewindActive;
}

- (float)rewindFillProgress {
    if (_rewindMaxSlots <= 0) return 0.0f;
    float r = (float)_rewindCount / (float)_rewindMaxSlots;
    if (r < 0.0f) r = 0.0f;
    if (r > 1.0f) r = 1.0f;
    return r;
}

- (uint8_t)turboMultiplier {
    return _turbo.multiplier;
}

- (const uint32_t*)getVideoBuffer {
    int idx = atomic_load_explicit(&_frontVideoIdx, memory_order_acquire);
    return _videoBuffers[idx];
}

static void* s_emu_thread_main(void* arg) {
    EmulatorBridge* bridge = (__bridge EmulatorBridge*)arg;
    [bridge runEmulationLoop];
    return NULL;
}

- (void)startEmulation {
    if (_isRunning) return;
    _isRunning = YES;
    _emuThreadActive = YES;
    pthread_create(&_emuThread, NULL, s_emu_thread_main, (__bridge void*)self);
}

- (void)stopEmulation {
    if (!_isRunning) return;
    _isRunning = NO;

    if (_emuThreadActive) {
        pthread_join(_emuThread, NULL);
        _emuThreadActive = NO;
    }
    [self disconnect];
}

- (void)runEmulationLoop {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t nextDeadlineNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint32_t kDisplayFrameUs = 16742; /* GBA_BASE_FRAME_US = ~59.7275 Hz (actual GBA timing) */
    while (_isRunning) {
        @autoreleasepool {
            pthread_mutex_lock(&_coreMutex);
            [self stepFrame];
            pthread_mutex_unlock(&_coreMutex);
        }
        uint32_t frameDelayUs = (_rewindActive && _socketFd < 0) ? kDisplayFrameUs : gba_turbo_get_frame_us(&_turbo);
        /* Single pacing mechanism. MAX is capped (GBA_MAX_FRAME_US) in core:
         * no 50us hot spin, no batching, no frameskip stacking. */
        nextDeadlineNs += (uint64_t)frameDelayUs * NSEC_PER_USEC;
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (nowNs > nextDeadlineNs + 4ULL * kDisplayFrameUs * NSEC_PER_USEC) {
            nextDeadlineNs = nowNs;
        }
        if (nextDeadlineNs > nowNs) {
            uint64_t waitNs = nextDeadlineNs - nowNs;
            if (_socketFd >= 0) {
                while (nowNs < nextDeadlineNs && _isRunning && _socketFd >= 0) {
                    int remMs = (int)((nextDeadlineNs - nowNs) / NSEC_PER_MSEC);
                    if (remMs < 1) remMs = 1;
                    if (remMs > 16) remMs = 16;
                    struct pollfd pfd = { .fd = _socketFd, .events = POLLIN, .revents = 0 };
                    int pr = poll(&pfd, 1, remMs);
                    if (pr > 0) {
                        pthread_mutex_lock(&_coreMutex);
                        [self processNetworkPackets];
                        pthread_mutex_unlock(&_coreMutex);
                    }
                    nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                }
            } else {
                struct timespec ts;
                ts.tv_sec = (time_t)(waitNs / NSEC_PER_SEC);
                ts.tv_nsec = (long)(waitNs % NSEC_PER_SEC);
                nanosleep(&ts, NULL);
            }
        }
    }
}

- (void)sendFrameHeartbeat {
    if (_socketFd < 0) return;
    if (_playerId == 0) {
        GBAPacketFrameSync fs;
        memset(&fs, 0, sizeof(fs));
        fs.frame_id = _frameId;
        fs.is_turbo = gba_turbo_is_active(&_turbo) ? 1 : 0;
        fs.multiplier = _turbo.multiplier;
        fs.is_paused = _isPaused ? 1 : 0;
        fs.flags = _localInSio ? 1 : 0;
        fs.local_send_data = _localSendData;
        [self sendPacketType:PKT_FRAME_SYNC payload:&fs length:sizeof(fs)];
    } else {
        GBAPacketFrameAck ack;
        memset(&ack, 0, sizeof(ack));
        ack.frame_id = _frameId;
        ack.local_send_data = _gba ? _gba->memory.io[REG_SIOMLT_SEND >> 1] : _localSendData;
        ack.siocnt = _gba ? _gba->sio.siocnt : 0;
        ack.ready = (uint8_t)(1 | (_localInSio ? 2 : 0) | (_sioActive ? 4 : 0));
        [self sendPacketType:PKT_FRAME_ACK payload:&ack length:sizeof(ack)];
    }
}

- (bool)handleIncomingHeader:(const GBALinkHeader*)hdr gotSIO:(bool*)gotSio outReply:(GBAPacketSIOMulti*)outReply {
    if (_socketFd < 0 || !hdr) return false;

    if (hdr->type == PKT_TURBO_STATE) {
        GBAPacketTurbo pkt;
        if ([self recvExpected:hdr out:&pkt size:sizeof(pkt)]) {
            if (gba_turbo_is_valid_multiplier(pkt.multiplier)) {
                gba_turbo_set_multiplier(&_turbo, pkt.multiplier);
            }
            gba_turbo_set_remote(&_turbo, hdr->player_id, pkt.is_turbo == 1);
        }
        return true;
    } else if (hdr->type == PKT_HANDSHAKE) {
        GBAPacketHandshake hs;
        if ([self recvExpected:hdr out:&hs size:sizeof(hs)] && _playerId == 0) {
            _peerReady = true;
            GBAPacketWelcome w;
            memset(&w, 0, sizeof(w));
            w.assigned_id = 1;
            w.total_players = 2;
            w.turbo_multiplier = _turbo.multiplier;
            w.flags = (gba_turbo_is_active(&_turbo) ? 1 : 0)
                    | (_isPaused ? 2 : 0)
                    | (_localInSio ? 4 : 0);
            w.host_frame = _frameId;
            strncpy(w.host_name, [_gameTitle UTF8String], sizeof(w.host_name) - 1);
            [self sendPacketType:PKT_WELCOME payload:&w length:sizeof(w)];
            if (_socketFd >= 0 && ![self sendHostStateSnapshot]) {
                [self disconnect];
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_WELCOME) {
        GBAPacketWelcome w;
        if ([self recvExpected:hdr out:&w size:sizeof(w)] && _playerId != 0) {
            if (gba_turbo_is_valid_multiplier(w.turbo_multiplier)) {
                gba_turbo_set_multiplier(&_turbo, w.turbo_multiplier);
            }
            gba_turbo_set_remote(&_turbo, 0, (w.flags & 1) != 0);
            _isPaused = (w.flags & 2) != 0;
            _peerInSio = (w.flags & 4) != 0;
            _remoteFrameId = w.host_frame;
            _frameId = w.host_frame;
            _peerReady = true;
            [self syncSIORegistersClearBusy:YES];
            [self sendFrameHeartbeat];
        }
        return true;
    } else if (hdr->type == PKT_FRAME_SYNC) {
        GBAPacketFrameSync fs;
        if ([self recvExpected:hdr out:&fs size:sizeof(fs)] && _playerId != 0) {
            _peerReady = true;
            _remoteFrameId = fs.frame_id;
            _peerInSio = (fs.flags & 1) != 0;
            if (gba_turbo_is_valid_multiplier(fs.multiplier)) {
                gba_turbo_set_multiplier(&_turbo, fs.multiplier);
            }
            gba_turbo_set_remote(&_turbo, 0, fs.is_turbo != 0);
            _isPaused = (fs.is_paused != 0);
            [self sendFrameHeartbeat];
        }
        return true;
    } else if (hdr->type == PKT_FRAME_ACK) {
        GBAPacketFrameAck ack;
        if ([self recvExpected:hdr out:&ack size:sizeof(ack)] && _playerId == 0) {
            _peerReady = true;
            _remoteFrameId = ack.frame_id;
            _peerInSio = (ack.ready & 2) != 0 || ((ack.siocnt & 0x3000) == 0x2000);
        }
        return true;
    } else if (hdr->type == PKT_PING) {
        GBAPacketPingPong ping;
        if ([self recvExpected:hdr out:&ping size:sizeof(ping)]) {
            [self sendPacketType:PKT_PONG payload:&ping length:sizeof(ping)];
        }
        return true;
    } else if (hdr->type == PKT_SIO_MULTI) {
        GBAPacketSIOMulti pkt;
        if ([self recvExpected:hdr out:&pkt size:sizeof(pkt)]) {
            if (_playerId == 0) {
                if (_sioWaitingTransferId != 0 && pkt.transfer_id == _sioWaitingTransferId) {
                    _sioReplyData = pkt.data[1];
                    _sioReplyReady = true;
                    if (outReply) *outReply = pkt;
                    if (gotSio) *gotSio = true;
                }
            } else {
                bool inMulti = _gba && (_localInSio || ((_gba->sio.siocnt & 0x3000) == 0x2000));
                uint16_t guestSend = _gba ? _gba->memory.io[REG_SIOMLT_SEND >> 1] : _localSendData;
                _transferCounter = pkt.transfer_id;

                if (inMulti && _gba) {
                    bool wasBusy = (_gba->sio.siocnt & 0x0080) != 0;
                    /* Hardware parity (GBATEK + mGBA lockstep _finishTransfer):
                     * every unit's SIOMULTI0-3 receive the same words after a
                     * transfer - [master, child1, child2, child3]. */
                    _gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                    _gba->memory.io[REG_SIOMULTI1 >> 1] = guestSend;
                    _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                    _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                    if (wasBusy) {
                        /* The Guest's own transfer was pending (its game set BUSY
                         * when it wrote SIOCNT start): finish it now that the Host
                         * word has arrived. Never complete on a local timer -
                         * it would fire before the Wi-Fi packet and hand the game
                         * stale data. */
                        if (mTimingIsScheduled(&_gba->timing, &_sioEvent)) {
                            mTimingDeschedule(&_gba->timing, &_sioEvent);
                        }
                        /* Clear status, keep READY|SLAVE, restore the unit's ID
                         * bits (hardware: ID is valid after the first transfer). */
                        uint16_t cnt = (_sioPendingSiocnt & ~0x00FC) | 0x0008 | 0x0004 |
                                       ((_playerId & 0x03) << 4);
                        _gba->sio.rcnt |= 1; /* SD line idle-high after transfer */
                        _gba->sio.siocnt = cnt;
                        _gba->memory.io[REG_SIOCNT >> 1] = cnt;
                        _sioWaitingTransferId = 0;
                        _sioReplyReady = false;
                        if (cnt & 0x4000) {
                            GBARaiseIRQ(_gba, GBA_IRQ_SIO, 0);
                        }
                    }
                }

                GBAPacketSIOMulti reply;
                memset(&reply, 0, sizeof(reply));
                reply.transfer_id = pkt.transfer_id;
                reply.data[0] = pkt.data[0];
                reply.data[_playerId] = inMulti ? guestSend : 0xFFFF;
                reply.frame_id = _frameId;
                [self sendPacketType:PKT_SIO_MULTI payload:&reply length:sizeof(reply)];
            }
        }
        return true;
    } else if (hdr->type == PKT_DISCONNECT) {
        [self disconnect];
        return false;
    } else if (hdr->type == PKT_SAVE_STATE) {
        if (_playerId != 0) {
            GBAPacketSaveState pkt;
            if ([self recvExpected:hdr out:&pkt size:sizeof(pkt)]) {
                BOOL saved = NO;
                bool transportOk = true;
                if (pkt.data_size == 0) {
                    if (pkt.slot >= 1 && pkt.slot <= 18) {
                        BOOL aligned = (_frameId == pkt.frame_id);
                        if (!_inRunFrame && _frameId < pkt.frame_id) {
                            uint32_t behind = (uint32_t)(pkt.frame_id - _frameId);
                            if (behind <= 16 && _core) {
                                while (_frameId < pkt.frame_id) {
                                    _core->runFrame(_core);
                                    _frameId++;
                                }
                                aligned = YES;
                            }
                        }
                        saved = mCoreSaveState(_core, (int)pkt.slot, 0) ? YES : NO;
                        if (saved) {
                            _transferCounter = pkt.transfer_counter;
                            if (aligned) {
                                _frameId = pkt.frame_id;
                                _remoteFrameId = pkt.frame_id;
                            }
                        }
                    }
                } else {
                    if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) {
                        [self sendStateAckWithFrame:pkt.frame_id kind:0 ok:NO];
                        [self disconnect];
                        return false;
                    }
                    uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                    int blobR = -1;
                    if (comp) {
                        blobR = gba_link_recv_state_blob(_socketFd, PKT_SAVE_STATE, comp, pkt.data_size, pkt.data_size);
                        if (blobR > 0 && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                            uLongf destLen = (uLongf)pkt.raw_size;
                            uint8_t* raw = (uint8_t*)malloc(destLen);
                            if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                                struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                                if (vf) {
                                    saved = mCoreLoadStateNamed(_core, vf, 0) ? YES : NO;
                                    vf->close(vf);
                                }
                            }
                            free(raw);
                        }
                    }
                    free(comp);
                    if (blobR <= 0) transportOk = false;
                    if (saved) {
                        _frameId = pkt.frame_id;
                        _remoteFrameId = pkt.frame_id;
                        _transferCounter = pkt.transfer_counter;
                        [self syncSIORegistersClearBusy:YES];
                        _ringRead = _ringWrite;
                    }
                }
                [self sendStateAckWithFrame:pkt.frame_id kind:0 ok:saved];
                if (!transportOk) {
                    [self disconnect];
                    return false;
                }
            }
        } else {
            char sink[64];
            int r = gba_link_recv_payload(_socketFd, hdr, sink, sizeof(sink));
            if (r == -1 || (r == 0 && hdr->length > 0)) {
                [self disconnect];
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_LOAD_STATE) {
        if (_playerId != 0) {
            GBAPacketLoadState pkt;
            if ([self recvExpected:hdr out:&pkt size:sizeof(pkt)]) {
                BOOL loaded = NO;
                bool transportOk = true;
                bool isBlob = (pkt.data_size != 0);
                if (pkt.data_size == 0) {
                    if (pkt.slot >= 1 && pkt.slot <= 18) {
                        loaded = mCoreLoadState(_core, (int)pkt.slot, 0) ? YES : NO;
                    }
                } else {
                    if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) {
                        [self sendStateAckWithFrame:pkt.frame_id kind:1 ok:NO];
                        [self disconnect];
                        return false;
                    }
                    uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                    int blobR = -1;
                    if (comp) {
                        blobR = gba_link_recv_state_blob(_socketFd, PKT_LOAD_STATE, comp, pkt.data_size, pkt.data_size);
                        if (blobR > 0 && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                            uLongf destLen = (uLongf)pkt.raw_size;
                            uint8_t* raw = (uint8_t*)malloc(destLen);
                            if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                                struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                                if (vf) {
                                    loaded = mCoreLoadStateNamed(_core, vf, 0) ? YES : NO;
                                    vf->close(vf);
                                }
                            }
                            free(raw);
                        }
                    }
                    free(comp);
                    if (blobR <= 0) transportOk = false;
                }
                if (loaded) {
                    BOOL aligned = (_frameId == pkt.frame_id);
                    if (!isBlob) {
                        if (!_inRunFrame && _frameId < pkt.frame_id && _core) {
                            uint32_t behind = (uint32_t)(pkt.frame_id - _frameId);
                            if (behind <= 16) {
                                while (_frameId < pkt.frame_id) {
                                    _core->runFrame(_core);
                                    _frameId++;
                                }
                                aligned = YES;
                            }
                        }
                    } else {
                        aligned = YES;
                    }
                    if (aligned) _frameId = pkt.frame_id;
                    _remoteFrameId = pkt.frame_id;
                    _transferCounter = pkt.transfer_counter;
                    [self syncSIORegistersClearBusy:YES];
                    _ringRead = _ringWrite;
                    if (!_inRunFrame && _core) _core->runFrame(_core);
                }
                [self sendStateAckWithFrame:pkt.frame_id kind:1 ok:loaded];
                if (!transportOk) {
                    [self disconnect];
                    return false;
                }
            }
        } else {
            char sink[64];
            int r = gba_link_recv_payload(_socketFd, hdr, sink, sizeof(sink));
            if (r == -1 || (r == 0 && hdr->length > 0)) {
                [self disconnect];
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_STATE_ACK) {
        GBAPacketStateAck ack;
        if ([self recvExpected:hdr out:&ack size:sizeof(ack)] && _playerId == 0) {
            if (_pendingSnapshotAck) {
                /* Ack for the join-time full snapshot; not a state-sync barrier. */
                _pendingSnapshotAck = false;
            } else if (ack.frame_id == _expectedStateAckFrame && ack.kind == _expectedStateAckKind) {
                _stateAckReceived = true;
                _stateAckOk = (ack.ok != 0);
                _stateAckKind = ack.kind;
                _stateAckFrame = ack.frame_id;
                _remoteFrameId = ack.frame_id;
            }
        }
        return true;
    } else if (hdr->type == PKT_PAUSE_SYNC) {
        GBAPacketPauseSync pkt;
        if ([self recvExpected:hdr out:&pkt size:sizeof(pkt)] && _playerId != 0) {
            if (pkt.is_paused && !_inRunFrame && _frameId < pkt.frame_id && _core) {
                uint32_t behind = (uint32_t)(pkt.frame_id - _frameId);
                if (behind <= 16) {
                    while (_frameId < pkt.frame_id) {
                        _core->runFrame(_core);
                        _frameId++;
                    }
                }
            }
            _isPaused = pkt.is_paused ? YES : NO;
            _remoteFrameId = pkt.frame_id;
            GBAPacketPauseAck pack = { .frame_id = _frameId, .is_paused = pkt.is_paused };
            [self sendPacketType:PKT_PAUSE_ACK payload:&pack length:sizeof(pack)];
        }
        return true;
    } else if (hdr->type == PKT_PAUSE_ACK) {
        GBAPacketPauseAck pack;
        if ([self recvExpected:hdr out:&pack size:sizeof(pack)] && _playerId == 0) {
            _pauseAckReceived = true;
            _remoteFrameId = pack.frame_id;
        }
        return true;
    } else {
        char sink[256];
        int r = gba_link_recv_payload(_socketFd, hdr, sink, sizeof(sink));
        if (r == -1 || (r == 0 && hdr->length > 0)) {
            [self disconnect];
            return false;
        }
        return true;
    }
}

- (void)processNetworkPackets {
    if (_socketFd < 0) return;
    GBALinkHeader hdr; /* socket permanently nonblocking (configure_socket) */
    while (_socketFd >= 0) {
        int r = gba_link_recv_header(_socketFd, &hdr);
        if (r == GBA_LINK_RECV_WOULDBLOCK) break;
        if (r <= 0) {
            [self disconnect];
            break;
        }
        if (![self handleIncomingHeader:&hdr gotSIO:NULL outReply:NULL]) break;
    }

}

- (void)finishSIOTransferCyclesLate:(uint32_t)cyclesLate {
    if (!_gba) return;

    /* Bounded, non-blocking peer-reply wait (mirrors Linux sio_finish_transfer_cb).
     * This callback runs inside runFrame (mTiming), so it must never poll()-block:
     * BUSY stays set and the event re-fires every ~1 ms of GBA time until the
     * reply lands or the wall-clock deadline expires (then the transfer finishes
     * with 0xFFFF in the peer slot, like hardware when a child never outputs). */
    if (_socketFd >= 0 && _sioWaitingTransferId != 0) {
        [self processNetworkPackets];
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        bool keepWaiting = !_sioReplyReady && _peerInSio && _socketFd >= 0 &&
                           nowNs < _sioWaitDeadlineNs;
        if (keepWaiting) {
            if (mTimingIsScheduled(&_gba->timing, &_sioEvent)) {
                mTimingDeschedule(&_gba->timing, &_sioEvent);
            }
            mTimingSchedule(&_gba->timing, &_sioEvent, 16780); /* ~1 ms of GBA time */
            return;
        }
    }

    /* Finish the transfer (mGBA lockstep _finishTransfer parity): the Host
     * slot carries the word latched when the transfer started; the peer slot
     * carries the Guest's reply, or 0xFFFF when the Guest never answered. */
    uint16_t peerWord = 0xFFFF;
    if (_socketFd >= 0 && _sioWaitingTransferId != 0 && _sioReplyReady) {
        peerWord = _sioReplyData;
    }
    _gba->memory.io[REG_SIOMULTI0 >> 1] = _sioStartWord;
    _gba->memory.io[REG_SIOMULTI1 >> 1] = peerWord;
    _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
    _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    _gba->sio.rcnt |= 1; /* SD line idle-high after transfer */

    uint16_t cnt = (_sioPendingSiocnt & ~0x00FC) | 0x0008;
    if (_socketFd < 0) {
        cnt |= 0x0040;
    }
    _gba->sio.siocnt = cnt;
    _gba->memory.io[REG_SIOCNT >> 1] = cnt;

    _sioWaitingTransferId = 0;
    _sioReplyReady = false;

    if (cnt & 0x4000) {
        GBARaiseIRQ(_gba, GBA_IRQ_SIO, cyclesLate);
    }
}

- (uint16_t)handleSIOWriteAddress:(uint32_t)address value:(uint16_t)value {
    if (!_gba) return value;

    if (address == REG_SIOMLT_SEND) {
        _localSendData = value;
        _gba->memory.io[REG_SIOMLT_SEND >> 1] = value;
        return value;
    }

    if (address == REG_SIOCNT) {
        if (value & 0x80) {
            _localSendData = _gba->memory.io[REG_SIOMLT_SEND >> 1];
            if (_socketFd >= 0) {
                _localInSio = ((value & 0x3000) == 0x2000) && ((_gba->sio.rcnt & 0xC000) != 0x8000);
                _sioActive = true;
            }
            if (_socketFd >= 0 && _playerId == 0) {
                if (_sioWaitingTransferId != 0) {
                    /* A transfer is already in flight: hardware ignores a second
                     * start until BUSY clears (mGBA lockstep only starts from
                     * TRANSFER_IDLE). */
                    return _sioPendingSiocnt;
                }
                _sioPendingSiocnt = (value & ~0x007C) | 0x0088;
                /* Latch the outgoing word and reset the receive registers at
                 * transfer start, exactly like hardware (GBATEK: SIOMULTI0-3
                 * "are automatically reset to FFFFh upon transfer start"). */
                _sioStartWord = _localSendData;
                _gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
                _gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
                _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                /* ALWAYS put a started transfer on the wire while connected.
                 * Gating the send on peerInSio deadlocked the "Waiting for
                 * other players" handshake: peerInSio is the Host's lagging
                 * belief about the Guest's SIO state (established via ACK, or
                 * never, if the game's RCNT/SIOCNT writes don't match the
                 * localInSio heuristic). The handshake game starts transfers
                 * before that belief is confirmed, so a gated Host never sent
                 * and the Guest's BUSY waited forever. finishSIOTransfer still
                 * only BLOCKS the wait while peerInSio is true, so a truly
                 * idle/unanswered peer completes with 0xFFFF after the transfer
                 * timer (zero-freeze preserved); the Guest completes off the
                 * live siocnt mode bits, so it answers even while peerInSio
                 * is still false. */
                _sioWaitingTransferId = ++_transferCounter;
                _sioReplyReady = false;
                _sioReplyData = 0xFFFF;
                _sioWaitDeadlineNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 100000000ull; /* 100 ms */
                /* Every started transfer goes on the wire - link handshake
                 * protocols legitimately repeat the same word back-to-back,
                 * so no word-dedup here (dropping one desyncs both games). */
                GBAPacketSIOMulti pkt;
                memset(&pkt, 0, sizeof(pkt));
                pkt.transfer_id = _sioWaitingTransferId;
                pkt.data[0] = _localSendData;
                pkt.siocnt = value;
                pkt.frame_id = _frameId;
                if ([self sendPacketType:PKT_SIO_MULTI payload:&pkt length:sizeof(pkt)] < 0) {
                    [self disconnect];
                    return (value & ~0x0080) | 0x0040;
                }
                int attached = _peerReady ? 1 : 0;
                int cycles = GBASIOCyclesPerTransfer[value & 3][attached];
                if (cycles <= 0) cycles = 12000;
                if (mTimingIsScheduled(&_gba->timing, &_sioEvent)) {
                    mTimingDeschedule(&_gba->timing, &_sioEvent);
                }
                mTimingSchedule(&_gba->timing, &_sioEvent, cycles);
                return _sioPendingSiocnt;
            } else if (_socketFd >= 0 && _playerId != 0) {
                /* Slave: only the Host starts a Multi-Play transfer (GBATEK:
                 * SIOCNT bit 7 is read-only for slaves). Keep BUSY set until
                 * the Host's packet arrives - the SIO_MULTI handler completes
                 * the transfer and raises the SIO IRQ. Completing on a local
                 * timer instead would fire before the Wi-Fi packet and hand
                 * the game the Host's stale/own word. */
                if ((_gba->sio.siocnt & 0x0080) == 0) {
                    uint16_t cnt = (value & ~0x00BC) | ((_playerId & 0x03) << 4) | 0x008C;
                    _sioPendingSiocnt = cnt;
                    _gba->sio.siocnt = cnt;
                    _gba->memory.io[REG_SIOCNT >> 1] = cnt;
                    return cnt;
                }
                return _gba->sio.siocnt; /* already BUSY: re-start ignored */
            } else {
                return (value & ~0x0080) | 0x0040;
            }
        } else if (_socketFd >= 0) {
            _localInSio = ((value & 0x3000) == 0x2000) && ((_gba->sio.rcnt & 0xC000) != 0x8000);
            _sioActive = ((value & 0x3000) == 0x2000);
            value = (value & ~0x003C) | ((_playerId & 0x03) << 4) | 0x0008;
            if (_playerId != 0) value |= 0x0004;
            _gba->sio.siocnt = value;
            _gba->memory.io[REG_SIOCNT >> 1] = value;
        }
        return value;
    }

    return value;
}

- (void)stepFrame {
    if (!_isRunning) return;

    /* Accept mid-game peer if Hosting */
    if (_linkMode == GBALinkModeHosting && _socketFd < 0 && _listenFd >= 0) {
        struct sockaddr_in clientAddr;
        socklen_t clientLen = sizeof(clientAddr);
        int newFd = accept(_listenFd, (struct sockaddr*)&clientAddr, &clientLen);
        if (newFd >= 0) {
            gba_link_configure_socket(newFd);
            _socketFd = newFd;
            _playerId = 0;
            _transferCounter = 0;
            _frameId = 0;
            _remoteFrameId = 0;
            _peerReady = false;
            _localInSio = false;
            _peerInSio = false;
            _sioWaitingTransferId = 0;
            _sioPendingSiocnt = 0;
            _sioReplyReady = false;
            _sioStartWord = 0xFFFF;
            _sioWaitDeadlineNs = 0;
            _sioActive = false;
            _lastHeartbeatNs = 0;
            _stateAckReceived = false;
            _stateAckOk = false;
            _pendingSnapshotAck = false;
            _pauseAckReceived = false;
            _isConnected = YES;
            _linkMode = GBALinkModeConnected;
            _isHost = YES;

            [self syncSIORegistersClearBusy:YES];

            char ipBuf[64] = "Peer";
            inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
            NSString* peerStr = [NSString stringWithUTF8String:ipBuf];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self.delegate emulatorDidConnectPeer:peerStr];
            });
        }
    }

    [self processNetworkPackets];

    if (_core && !_isPaused) {
        if (_socketFd >= 0 && _peerReady) {
            uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            /* Symmetric lockstep window (same as Linux): allow a few frames of
             * lead on both sides so frame pacing does not depend on Wi-Fi RTT. */
            int32_t maxLead = (_localInSio || _peerInSio) ? 8 : 6;
            if ((int32_t)(_frameId - _remoteFrameId) > maxLead) {
                if ((nowNs - _lastHeartbeatNs) >= 20000000ULL) {
                    [self sendFrameHeartbeat];
                    _lastHeartbeatNs = nowNs;
                }
                return;
            }
        }

        uint32_t pulse = (_spamKeys != 0 && (_spamTick++ % 4) < 2) ? _spamKeys : 0;
        _core->setKeys(_core, atomic_load_explicit(&_touchKeys, memory_order_acquire) | atomic_load_explicit(&_controllerKeys, memory_order_acquire) | pulse);
        if (_rewindActive && _socketFd < 0) {
            if (_gba) _gba->video.frameskip = 0;
            _rewindPlaybackTick++;
            int steps = 0;
            if (_rewindSpeed <= 1) steps = ((_rewindPlaybackTick % 4) == 0) ? 1 : 0;
            else if (_rewindSpeed == 2) steps = ((_rewindPlaybackTick % 2) == 0) ? 1 : 0;
            else if (_rewindSpeed == 3) steps = 1;
            else if (_rewindSpeed == 4) steps = 2;
            else steps = 4;
            for (int st = 0; st < steps; st++) {
                if (![self rewindStep]) break;
            }
        } else {
            bool turboOn = gba_turbo_is_active(&_turbo);
            if (_gba) _gba->video.frameskip = 0; /* deadline-only pacing (no double-count) */

            if (_socketFd < 0 && _rewindMaxSlots > 0 && _rewindIntervalFrames > 0) {
                if ((_rewindFrameTick++ % (uint32_t)_rewindIntervalFrames) == 0) {
                    uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    /* Throttle zlib snapshot compression to max ~5/sec during fast-forward to avoid CPU spikes */
                    if (!turboOn || (nowNs - _lastRewindSnapNs) >= 200000000ULL) {
                        [self captureRewindSnapshot];
                        _lastRewindSnapNs = nowNs;
                    }
                }
            }
            if (_socketFd >= 0) [self processNetworkPackets];
            _inRunFrame = true;
            _core->runFrame(_core);
            _inRunFrame = false;
            _frameId++;

            if (_socketFd >= 0) {
                [self sendFrameHeartbeat];
                _lastHeartbeatNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            }
        }

        /* Swap double-buffered video output atomically so Metal never reads mid-frame */
        int completedIdx = 1 - atomic_load_explicit(&_frontVideoIdx, memory_order_relaxed);
        atomic_store_explicit(&_frontVideoIdx, completedIdx, memory_order_release);
        _core->setVideoBuffer(_core, (color_t*)_videoBuffers[1 - completedIdx], GBA_WIDTH);

        if (_autoSaveIntervalSec > 0) {
            uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (_lastAutoSaveNs == 0) _lastAutoSaveNs = nowNs;
            if ((nowNs - _lastAutoSaveNs) >= (uint64_t)_autoSaveIntervalSec * NSEC_PER_SEC) {
                [self flushSave];
                _lastAutoSaveNs = nowNs;
            }
        }
    }
}

@end
