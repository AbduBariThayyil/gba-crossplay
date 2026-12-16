#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, GBALinkMode) {
    GBALinkModeSinglePlayer = 0,
    GBALinkModeHosting = 1,
    GBALinkModeConnected = 2
};

@protocol EmulatorBridgeDelegate <NSObject>
- (void)emulatorDidUpdateTurboState:(BOOL)isTurbo multiplier:(uint8_t)multiplier;
- (void)emulatorDidConnectPeer:(NSString*)peerIP;
- (void)emulatorDidDisconnect;
@end

@interface EmulatorBridge : NSObject

@property (class, readonly, strong) EmulatorBridge* shared;
@property (nonatomic, weak) id<EmulatorBridgeDelegate> delegate;
@property (nonatomic, readonly) BOOL isRunning;
@property (nonatomic, readonly) BOOL isPaused;
@property (nonatomic, readonly) BOOL isConnected;
@property (nonatomic, readonly) GBALinkMode linkMode;
@property (nonatomic, readonly) BOOL isHostOrSinglePlayer;
@property (nonatomic, readonly) BOOL isTurboActive;
@property (nonatomic, readonly) BOOL isRewinding;
@property (nonatomic, readonly) float rewindFillProgress;
@property (nonatomic, readonly) uint8_t turboMultiplier;
@property (nonatomic, readonly) NSString* gameTitle;
@property (nonatomic, readonly) NSString* romPath;

@property (nonatomic, readonly) BOOL isHost;

+ (instancetype)shared;

- (BOOL)loadROMAtPath:(NSString*)romPath;
- (void)startEmulation;
- (void)stopEmulation;
- (void)setPaused:(BOOL)paused;

/* Link Remote (My Boy! style Host / Join mid-game) */
- (BOOL)startHostingOnPort:(uint16_t)port;
- (BOOL)connectToHost:(NSString*)hostAddress port:(uint16_t)port;
- (void)disconnect;

/* Save States (slots 1..9; auto-synced when hosting Link Mode) */
- (BOOL)saveStateSlot:(int)slot;
- (BOOL)loadStateSlot:(int)slot;
- (void)saveStateSlotAsync:(int)slot completion:(nullable void (^)(BOOL ok))completion;
- (void)loadStateSlotAsync:(int)slot completion:(nullable void (^)(BOOL ok))completion;

/* Multiplayer Save States (Host only, slots 10..18 reserved for multiplayer sync) */
- (BOOL)saveMultiplayerStateSlot:(int)slot;
- (BOOL)loadMultiplayerStateSlot:(int)slot;
- (void)saveMultiplayerStateSlotAsync:(int)slot completion:(nullable void (^)(BOOL ok))completion;
- (void)loadMultiplayerStateSlotAsync:(int)slot completion:(nullable void (^)(BOOL ok))completion;

/* Input updates */
- (void)setKeys:(uint32_t)keysBitmask;
- (void)setControllerKeys:(uint32_t)keysBitmask;
- (void)setSpamKeys:(uint32_t)spamBitmask;
- (void)setTurboActive:(BOOL)active;
- (void)setTurboMultiplier:(uint8_t)multiplier;
- (void)setRewindActive:(BOOL)active;

/* Settings & Persistence */
- (void)configureRewindMinutes:(int)minutes intervalFrames:(int)intervalFrames;
- (void)setRewindSpeed:(int)speed; /* 1=0.5x, 2=1x, 3=2x, 4=4x, 5=8x */
- (void)setPersistenceResumeOnStart:(BOOL)resumeOnStart persistentRewind:(BOOL)persistentRewind;
- (void)savePersistenceSnapshotAsync;
- (void)setAutoSaveIntervalSec:(int)seconds;
- (void)flushSave;

/* Render buffer access (240x160 RGBA32) */
- (const uint32_t*)getVideoBuffer;

@end

NS_ASSUME_NONNULL_END
