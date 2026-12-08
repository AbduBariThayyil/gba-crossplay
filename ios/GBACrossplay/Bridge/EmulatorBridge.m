#import "EmulatorBridge.h"
#import <UIKit/UIKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>

#include "link_protocol.h"
#include "turbo_sync.h"

#include <mgba/core/core.h>
#include <mgba/core/interface.h>
#include <mgba/core/serialize.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <zlib.h>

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
    pthread_t _emuThread;
    BOOL _emuThreadActive;

    /* UDP Discovery Beacon (when hosting) */
    pthread_t _beaconThread;
    volatile bool _beaconRunning;
    uint16_t _hostPort;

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
}
- (void)processNetworkPackets;
- (void)pushAudioLeft:(int16_t)left right:(int16_t)right;
- (uint16_t)handleSIOWriteAddress:(uint32_t)address value:(uint16_t)value;
@end

static void s_av_post_audio(struct mAVStream* stream, int16_t left, int16_t right) {
    struct IOSAVStream* custom = (struct IOSAVStream*)stream;
    EmulatorBridge* b = custom ? custom->bridge : nil;
    if (!b) return;

    b->_samplePollCounter++;
    if (b->_socketFd >= 0 && b->_playerId != 0 && (b->_samplePollCounter & 63) == 0) {
        [b processNetworkPackets];
    }

    bool turboOn = gba_turbo_is_active(&b->_turbo);
    uint8_t mult = b->_turbo.multiplier;
    int16_t outL = left;
    int16_t outR = right;
    if (turboOn) {
        if (mult == GBA_SPEED_MAX || (mult >= 2 && mult <= 16)) {
            uint32_t target = (mult == GBA_SPEED_MAX) ? 16 : (uint32_t)mult;
            b->_turboAccL += left;
            b->_turboAccR += right;
            b->_turboAccCount++;
            if (b->_turboAccCount < target) return;
            outL = (int16_t)(b->_turboAccL / (int32_t)b->_turboAccCount);
            outR = (int16_t)(b->_turboAccR / (int32_t)b->_turboAccCount);
            b->_turboAccL = 0; b->_turboAccR = 0; b->_turboAccCount = 0;
        }
    } else {
        b->_turboAccL = 0; b->_turboAccR = 0; b->_turboAccCount = 0;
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
        _emuQueue = dispatch_queue_create("cc.daudau.gba.crossplay.emu", DISPATCH_QUEUE_SERIAL);
        pthread_mutex_init(&_coreMutex, NULL);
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
    if (_socketFd >= 0 && _playerId != 0 && (_samplePollCounter & 63) == 0) {
        [self processNetworkPackets];
    }

    bool turboOn = gba_turbo_is_active(&_turbo);
    uint8_t mult = _turbo.multiplier;
    int16_t outL = left;
    int16_t outR = right;
    if (turboOn) {
        if (mult == GBA_SPEED_MAX) {
            _turboAccL += left;
            _turboAccR += right;
            _turboAccCount++;
            if (_turboAccCount < 16) return;
            outL = (int16_t)(_turboAccL / (int32_t)_turboAccCount);
            outR = (int16_t)(_turboAccR / (int32_t)_turboAccCount);
            _turboAccL = 0; _turboAccR = 0; _turboAccCount = 0;
        } else if (mult >= 2 && mult <= 16) {
            _turboAccL += left;
            _turboAccR += right;
            _turboAccCount++;
            if (_turboAccCount < mult) return;
            outL = (int16_t)(_turboAccL / (int32_t)_turboAccCount);
            outR = (int16_t)(_turboAccR / (int32_t)_turboAccCount);
            _turboAccL = 0; _turboAccR = 0; _turboAccCount = 0;
        }
    } else {
        _turboAccL = 0; _turboAccR = 0; _turboAccCount = 0;
    }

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

- (void)teardownCore {
    [self flushSave];
    if (_gba) {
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
            _sioDriver.d.writeRegister = s_sio_write_register;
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

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NO;

    gba_link_configure_socket(fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port ? port : GBA_LINK_DEFAULT_PORT);
    if (inet_pton(AF_INET, [hostAddress UTF8String], &addr.sin_addr) != 1) {
        close(fd);
        return NO;
    }

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return NO;
    }

    _socketFd = fd;
    _playerId = 1;
    _transferCounter = 0;
    _isConnected = YES;
    _linkMode = GBALinkModeConnected;
    _isHost = NO;
    gba_turbo_init(&_turbo, 1, _turbo.multiplier);
    gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);

    if (_gba) {
        uint16_t siocnt = _gba->memory.io[REG_SIOCNT >> 1];
        siocnt = (siocnt & ~0x003C) | (1 << 4) | 0x0008 | 0x0004;
        siocnt &= ~0x00C0;
        _gba->memory.io[REG_SIOCNT >> 1] = siocnt;
    }

    GBAPacketHandshake hs;
    memset(&hs, 0, sizeof(hs));
    strncpy(hs.game_title, [_gameTitle UTF8String], sizeof(hs.game_title) - 1);
    hs.requested_slot = 1;
    hs.protocol_version = 1;
    gba_link_send_packet(_socketFd, PKT_HANDSHAKE, 1, &hs, sizeof(hs));

    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate emulatorDidConnectPeer:hostAddress];
    });
    return YES;
}

- (void)disconnect {
    [self stopBeacon];
    if (_listenFd >= 0) {
        close(_listenFd);
        _listenFd = -1;
    }
    if (_socketFd >= 0) {
        gba_link_send_packet(_socketFd, PKT_DISCONNECT, _playerId, NULL, 0);
        close(_socketFd);
        _socketFd = -1;
    }
    _playerId = 0;
    _transferCounter = 0;
    _isConnected = NO;
    _linkMode = GBALinkModeSinglePlayer;
    _isHost = NO;
    gba_turbo_init(&_turbo, 0, _turbo.multiplier);
    gba_turbo_set_callback(&_turbo, s_turbo_callback, (__bridge void*)self);

    if (_gba) {
        _gba->memory.io[REG_SIOCNT >> 1] &= ~0x003C;
        _gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
        _gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
        _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
        _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    }

    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate emulatorDidDisconnect];
    });
}

- (BOOL)isHostOrSinglePlayer {
    return !(_linkMode == GBALinkModeConnected && _playerId != 0);
}

- (BOOL)saveStateSlot:(int)slot {
    if (![self isHostOrSinglePlayer]) return NO;
    if (slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        if (_core) ok = mCoreSaveState(_core, slot, 0);
    });
    return ok;
}

- (BOOL)loadStateSlot:(int)slot {
    if (![self isHostOrSinglePlayer]) return NO;
    if (slot < 1 || slot > 9) return NO;
    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        if (_core) ok = mCoreLoadState(_core, slot, 0);
    });
    return ok;
}

/* Multiplayer Save/Load - Host only, uses dedicated slots 10-18 */
- (BOOL)saveMultiplayerStateSlot:(int)slot {
    if (![self isHost]) return NO;
    if (slot < 1 || slot > 9) return NO;
    int mpSlot = slot + 9; // Map to slots 10-18

    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        if (!_core) return;

        /* Serialize save state to memory */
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
                            /* Broadcast to guest */
                            if (_socketFd >= 0) {
                                GBAPacketSaveState pkt;
                                pkt.slot = (uint32_t)slot;
                                pkt.crc32 = 0; // TODO: compute CRC
                                pkt.data_size = (uint32_t)compBound;

                                if (gba_link_send_packet(_socketFd, PKT_SAVE_STATE, _playerId, &pkt, sizeof(pkt)) == 0) {
                                    gba_link_send_packet(_socketFd, PKT_SAVE_STATE, _playerId, comp, (uint16_t)compBound);
                                }
                            }
                            /* Save locally */
                            ok = mCoreSaveState(_core, mpSlot, 0);
                        }
                        if (comp) free(comp);
                    }
                    free(raw);
                }
            }
        }
        vf->close(vf);
    });
    return ok;
}

- (BOOL)loadMultiplayerStateSlot:(int)slot {
    if (![self isHost]) return NO;
    if (slot < 1 || slot > 9) return NO;
    int mpSlot = slot + 9; // Map to slots 10-18

    __block BOOL ok = NO;
    dispatch_sync(_emuQueue, ^{
        if (!_core) return;

        /* Load locally first */
        ok = mCoreLoadState(_core, mpSlot, 0);

        /* Broadcast to guest */
        if (ok && _socketFd >= 0) {
            struct VFile* vf = VFileMemChunk(NULL, 0);
            if (vf && mCoreSaveStateNamed(_core, vf, 0)) {
                size_t sz = vf->size(vf);
                if (sz > 0) {
                    uint8_t* raw = (uint8_t*)malloc(sz);
                    if (raw) {
                        vf->seek(vf, 0, SEEK_SET);
                        if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                            uLongf compBound = compressBound((uLong)sz);
                            uint8_t* comp = (uint8_t*)malloc(compBound);
                            if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                                GBAPacketLoadState pkt;
                                pkt.slot = (uint32_t)slot;
                                pkt.crc32 = 0;
                                pkt.data_size = (uint32_t)compBound;

                                if (gba_link_send_packet(_socketFd, PKT_LOAD_STATE, _playerId, &pkt, sizeof(pkt)) == 0) {
                                    gba_link_send_packet(_socketFd, PKT_LOAD_STATE, _playerId, comp, (uint16_t)compBound);
                                }
                            }
                            if (comp) free(comp);
                        }
                        free(raw);
                    }
                }
                vf->close(vf);
            }
        }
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
    _isPaused = paused;
}

- (void)setTurboActive:(BOOL)active {
    if (![self isHostOrSinglePlayer]) return;
    if (gba_turbo_set_local(&_turbo, active)) {
        if (_socketFd >= 0) {
            GBAPacketTurbo pkt;
            pkt.is_turbo = active ? 1 : 0;
            pkt.multiplier = _turbo.multiplier;
            pkt.sender_id = _playerId;
            gba_link_send_packet(_socketFd, PKT_TURBO_STATE, _playerId, &pkt, sizeof(pkt));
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
        bool turboOn = gba_turbo_is_active(&_turbo);
        uint8_t mult = _turbo.multiplier;
        uint32_t frameDelayUs;
        if (_rewindActive && _socketFd < 0) {
            frameDelayUs = kDisplayFrameUs;
        } else if (turboOn && mult == GBA_SPEED_MAX) {
            frameDelayUs = 0;
        } else if (turboOn && mult >= 2 && mult <= 16) {
            frameDelayUs = kDisplayFrameUs; /* stepFrame batches mult frames per 60Hz tick */
        } else if (!turboOn) {
            frameDelayUs = kDisplayFrameUs;
        } else {
            frameDelayUs = gba_turbo_get_frame_us(&_turbo);
        }
        if (frameDelayUs == 0) {
            /* Unbounded fast-forward: minimal yield to prevent starvation */
            struct timespec ts = {0, 50000};
            nanosleep(&ts, NULL);
            nextDeadlineNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            continue;
        }
        nextDeadlineNs += (uint64_t)frameDelayUs * NSEC_PER_USEC;
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (nowNs > nextDeadlineNs + 4ULL * kDisplayFrameUs * NSEC_PER_USEC) {
            nextDeadlineNs = nowNs;
        }
        if (nextDeadlineNs > nowNs) {
            uint64_t waitNs = nextDeadlineNs - nowNs;
            struct timespec ts;
            ts.tv_sec = (time_t)(waitNs / NSEC_PER_SEC);
            ts.tv_nsec = (long)(waitNs % NSEC_PER_SEC);
            nanosleep(&ts, NULL);
        }
    }
}

- (bool)handleIncomingHeader:(const GBALinkHeader*)hdr gotSIO:(bool*)gotSio outReply:(GBAPacketSIOMulti*)outReply {
    if (_socketFd < 0 || !hdr) return false;

    if (hdr->type == PKT_TURBO_STATE) {
        GBAPacketTurbo pkt;
        if (gba_link_recv_payload(_socketFd, hdr, &pkt, sizeof(pkt)) > 0) {
            if (pkt.multiplier >= 2 && pkt.multiplier <= 8) {
                _turbo.multiplier = pkt.multiplier;
            }
            gba_turbo_set_remote(&_turbo, hdr->player_id, pkt.is_turbo == 1);
        }
        return true;
    } else if (hdr->type == PKT_HANDSHAKE) {
        GBAPacketHandshake hs;
        if (gba_link_recv_payload(_socketFd, hdr, &hs, sizeof(hs)) > 0 && _playerId == 0) {
            GBAPacketWelcome w;
            memset(&w, 0, sizeof(w));
            w.assigned_id = 1;
            w.total_players = 2;
            w.turbo_multiplier = _turbo.multiplier;
            strncpy(w.host_name, [_gameTitle UTF8String], sizeof(w.host_name) - 1);
            gba_link_send_packet(_socketFd, PKT_WELCOME, 0, &w, sizeof(w));
        }
        return true;
    } else if (hdr->type == PKT_PING) {
        GBAPacketPingPong ping;
        if (gba_link_recv_payload(_socketFd, hdr, &ping, sizeof(ping)) > 0) {
            gba_link_send_packet(_socketFd, PKT_PONG, _playerId, &ping, sizeof(ping));
        }
        return true;
    } else if (hdr->type == PKT_SIO_MULTI) {
        GBAPacketSIOMulti pkt;
        if (gba_link_recv_payload(_socketFd, hdr, &pkt, sizeof(pkt)) > 0) {
            if (_playerId == 0) {
                if (outReply) *outReply = pkt;
                if (gotSio) *gotSio = true;
            } else {
                GBAPacketSIOMulti reply;
                memset(&reply, 0, sizeof(reply));
                reply.transfer_id = pkt.transfer_id;
                reply.data[0] = pkt.data[0];
                reply.data[_playerId] = _localSendData;
                gba_link_send_packet(_socketFd, PKT_SIO_MULTI, _playerId, &reply, sizeof(reply));

                if (_gba) {
                    _gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                    _gba->memory.io[REG_SIOMULTI1 >> 1] = _localSendData;
                    _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                    _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                    _gba->memory.io[REG_SIOCNT >> 1] &= ~0x00C0;
                    if (_gba->memory.io[REG_SIOCNT >> 1] & 0x4000) {
                        GBARaiseIRQ(_gba, GBA_IRQ_SIO, 0);
                    }
                }
            }
        }
        return true;
    } else if (hdr->type == PKT_DISCONNECT) {
        [self disconnect];
        return false;
    } else if (hdr->type == PKT_SAVE_STATE) {
        if (_playerId != 0) {
            /* Guest: receive and apply save state */
            GBAPacketSaveState pkt;
            if (gba_link_recv_payload(_socketFd, hdr, &pkt, sizeof(pkt)) > 0) {
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_payload(_socketFd, hdr, comp, pkt.data_size) > 0) {
                    uLongf destLen = (uLongf)(pkt.data_size * 4); // rough estimate
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            int mpSlot = (int)pkt.slot + 9;
                            mCoreLoadStateNamed(_core, vf, 0);
                            vf->close(vf);
                        }
                    }
                    free(raw);
                }
                free(comp);
            }
        }
        return true;
    } else if (hdr->type == PKT_LOAD_STATE) {
        if (_playerId != 0) {
            /* Guest: receive and apply load state */
            GBAPacketLoadState pkt;
            if (gba_link_recv_payload(_socketFd, hdr, &pkt, sizeof(pkt)) > 0) {
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_payload(_socketFd, hdr, comp, pkt.data_size) > 0) {
                    uLongf destLen = (uLongf)(pkt.data_size * 4);
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            int mpSlot = (int)pkt.slot + 9;
                            mCoreLoadStateNamed(_core, vf, 0);
                            _core->runFrame(_core);
                            vf->close(vf);
                        }
                    }
                    free(raw);
                }
                free(comp);
            }
        }
        return true;
    } else {
        char sink[256];
        gba_link_recv_payload(_socketFd, hdr, sink, sizeof(sink));
        return true;
    }
}

- (void)processNetworkPackets {
    if (_socketFd < 0) return;

    int flags = fcntl(_socketFd, F_GETFL, 0);
    fcntl(_socketFd, F_SETFL, flags | O_NONBLOCK);

    GBALinkHeader hdr;
    while (_socketFd >= 0) {
        int r = gba_link_recv_header(_socketFd, &hdr);
        if (r == GBA_LINK_RECV_WOULDBLOCK) break;
        if (r <= 0) {
            [self disconnect];
            break;
        }
        if (![self handleIncomingHeader:&hdr gotSIO:NULL outReply:NULL]) break;
    }

    if (_socketFd >= 0) {
        fcntl(_socketFd, F_SETFL, flags);
    }
}

- (uint16_t)handleSIOWriteAddress:(uint32_t)address value:(uint16_t)value {
    if (!_gba) return value;

    if (address == REG_SIOMLT_SEND) {
        _localSendData = value;
        if (_socketFd >= 0 && _playerId != 0) {
            [self processNetworkPackets];
        }
        return value;
    }

    if (address == REG_SIOCNT) {
        if (value & 0x80) {
            if (_socketFd >= 0) {
                if (_playerId == 0) {
                    /* Master: Send multi packet to Client with proper timing for Gen 3 multiplayer */
                    GBAPacketSIOMulti pkt;
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.transfer_id = ++_transferCounter;
                    pkt.data[0] = _localSendData;
                    pkt.siocnt = value;

                    if (gba_link_send_packet(_socketFd, PKT_SIO_MULTI, 0, &pkt, sizeof(pkt)) < 0) {
                        [self disconnect];
                        return (value & ~0x0080) | 0x0040;
                    }

                    bool gotReply = false;
                    GBAPacketSIOMulti clientPkt;
                    memset(&clientPkt, 0, sizeof(clientPkt));

                    int flags = fcntl(_socketFd, F_GETFL, 0);
                    fcntl(_socketFd, F_SETFL, flags | O_NONBLOCK);

                    /* Extended timeout for Gen 3 multiplayer handshake (Pokémon Quetzal needs ~50-100ms) */
                    for (int attempt = 0; attempt < 120 && !gotReply && _socketFd >= 0; attempt++) {
                        GBALinkHeader replyHdr;
                        int r = gba_link_recv_header(_socketFd, &replyHdr);
                        if (r > 0) {
                            if (![self handleIncomingHeader:&replyHdr gotSIO:&gotReply outReply:&clientPkt]) break;
                            continue;
                        } else if (r == GBA_LINK_RECV_WOULDBLOCK) {
                            struct pollfd pfd = { .fd = _socketFd, .events = POLLIN, .revents = 0 };
                            if (poll(&pfd, 1, 1) <= 0) continue;
                        } else {
                            [self disconnect];
                            break;
                        }
                    }

                    if (_socketFd >= 0) {
                        fcntl(_socketFd, F_SETFL, flags);
                    }

                    if (gotReply && _gba) {
                        /* Set SIOCNT: Clear Start bit (7), Clear Error bit (6), Set Ready bit (3) */
                        _gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                        _gba->memory.io[REG_SIOMULTI1 >> 1] = clientPkt.data[1];
                        _gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                        _gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                        value = (value & ~0x00C0) | 0x0008;
                        if (value & 0x4000) {
                            GBARaiseIRQ(_gba, GBA_IRQ_SIO, 0);
                        }
                    } else {
                        /* Link timeout: set Error bit (6), clear Start bit (7) */
                        value = (value & ~0x0080) | 0x0040;
                    }
                } else {
                    /* Slave: drain any pending packets */
                    [self processNetworkPackets];
                }
            } else {
                /* No cable connected in single player: clear Start bit, set Error bit */
                value = (value & ~0x0080) | 0x0040;
            }
        } else if (_socketFd >= 0) {
            /* Keep Ready bit set when cable is connected */
            value |= 0x0008;
            if (_playerId != 0) value |= 0x0004;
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
            _isConnected = YES;
            _linkMode = GBALinkModeConnected;

            if (_gba) {
                uint16_t siocnt = _gba->memory.io[REG_SIOCNT >> 1];
                siocnt = (siocnt & ~0x003C) | 0x0008;
                siocnt &= ~0x00C0;
                _gba->memory.io[REG_SIOCNT >> 1] = siocnt;
            }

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
        uint32_t pulse = (_spamKeys != 0 && (_spamTick++ % 4) < 2) ? _spamKeys : 0;
        _core->setKeys(_core, atomic_load_explicit(&_touchKeys, memory_order_acquire) | atomic_load_explicit(&_controllerKeys, memory_order_acquire) | pulse);
        if (_rewindActive && _socketFd < 0) {
            if (_gba) _gba->video.frameskip = 0;
            if ((_rewindPlaybackTick++ % 2) == 0) {
                [self rewindStep];
            }
        } else {
            bool turboOn = gba_turbo_is_active(&_turbo);
            bool isMax = (turboOn && _turbo.multiplier == GBA_SPEED_MAX);
            if (_gba) {
                if (isMax) {
                    _gba->video.frameskip = 7;
                } else if (turboOn && _turbo.multiplier >= 3 && _turbo.multiplier <= 16) {
                    _gba->video.frameskip = _turbo.multiplier - 1;
                } else {
                    _gba->video.frameskip = 0;
                }
            }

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
            int batch = 1;
            if (isMax) {
                batch = 12;
            } else if (turboOn && _turbo.multiplier >= 2 && _turbo.multiplier <= 16) {
                batch = (int)_turbo.multiplier;
            }
            for (int f = 0; f < batch; f++) {
                if (f > 0) {
                    _core->setKeys(_core, atomic_load_explicit(&_touchKeys, memory_order_acquire) | atomic_load_explicit(&_controllerKeys, memory_order_acquire) | pulse);
                }
                if (_socketFd >= 0) [self processNetworkPackets];
                _core->runFrame(_core);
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
