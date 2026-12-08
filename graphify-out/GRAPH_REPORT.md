# Graph Report - gba-crossplay  (2026-12-08)

## Corpus Check
- Corpus is ~30,870 words - fits in a single context window. You may not need a graph.

## Summary
- 508 nodes · 1207 edges · 25 communities (14 shown, 11 thin omitted)
- Extraction: 89% EXTRACTED · 11% INFERRED · 0% AMBIGUOUS · INFERRED: 131 edges (avg confidence: 0.85)
- Token cost: 0 input · 0 output

## Community Hubs (Navigation)
- Community 0
- Community 1
- Community 2
- Community 3
- Community 4
- Community 5
- Community 6
- Community 7
- Community 9
- Community 11
- Community 12
- Community 13
- Community 14
- Community 15
- Community 16
- Community 17
- Community 18
- Community 20

## God Nodes (most connected - your core abstractions)
1. `main()` - 46 edges
2. `EmulatorBridge` - 44 edges
3. `MainActivity` - 43 edges
4. `ContentView` - 30 edges
5. `GBAEmulator` - 25 edges
6. `VirtualGamepad` - 21 edges
7. `main()` - 21 edges
8. `DPadTouchUIView` - 17 edges
9. `BonjourDiscovery` - 15 edges
10. `BridgeObserver` - 15 edges

## Surprising Connections (you probably didn't know these)
- `on_turbo_cb()` --calls--> `gba_link_send_packet()`  [INFERRED]
  android/app/src/main/cpp/jni_bridge.c → core/link_protocol.c
- `av_post_audio()` --calls--> `gba_turbo_is_active()`  [INFERRED]
  android/app/src/main/cpp/jni_bridge.c → core/turbo_sync.c
- `handle_packet()` --calls--> `gba_turbo_is_valid_multiplier()`  [INFERRED]
  android/app/src/main/cpp/jni_bridge.c → core/turbo_sync.c
- `handle_packet()` --calls--> `gba_turbo_set_multiplier()`  [INFERRED]
  android/app/src/main/cpp/jni_bridge.c → core/turbo_sync.c
- `handle_packet()` --calls--> `gba_turbo_set_remote()`  [INFERRED]
  android/app/src/main/cpp/jni_bridge.c → core/turbo_sync.c

## Import Cycles
- None detected.

## Communities (25 total, 11 thin omitted)

### Community 0 - "Community 0"
Cohesion: 0.07
Nodes (20): .remapOverlayBar, DPadTouchUIView, .spamMask, DraggableControl, .body, GamepadLayoutSettings, Snapshot, LiveTouchInputState (+12 more)

### Community 1 - "Community 1"
Cohesion: 0.10
Nodes (45): av_post_audio(), capture_rewind_snapshot(), configure_rewind(), disconnect_internal(), flush_save_internal(), free_rewind_ring(), handle_packet(), is_host_or_sp() (+37 more)

### Community 2 - "Community 2"
Cohesion: 0.06
Nodes (48): EmulatorBridge, -captureRewindSnapshot, -configureRewindMinutesintervalFrames, -connectToHostport, -dealloc, -disconnect, -flushSave, -freeRewindRing (+40 more)

### Community 3 - "Community 3"
Cohesion: 0.13
Nodes (46): compute_frame_us(), gba_turbo_get_frame_us(), gba_turbo_init(), gba_turbo_is_active(), gba_turbo_is_valid_multiplier(), gba_turbo_set_callback(), gba_turbo_set_local(), gba_turbo_set_multiplier() (+38 more)

### Community 4 - "Community 4"
Cohesion: 0.13
Nodes (10): BridgeObserver, ContentView, .body, .buttonPickerPopover, .homeMenuView, .librarySheet, .lobbySheet, .settingsSheet (+2 more)

### Community 5 - "Community 5"
Cohesion: 0.09
Nodes (7): GBACrossplayApp, .body, Notification.Name, MetalView, Coordinator, MetalKit, SwiftUI

### Community 6 - "Community 6"
Cohesion: 0.15
Nodes (4): Combine, BonjourDiscovery, DiscoveredHost, Network

### Community 9 - "Community 9"
Cohesion: 0.18
Nodes (3): Foundation, GameController, GameControllerManager

### Community 11 - "Community 11"
Cohesion: 0.22
Nodes (8): GBABrowser, create_cover_texture(), draw_char(), draw_string(), gba_browser_free(), gba_browser_run(), gba_browser_scan(), load_png_rgba()

### Community 13 - "Community 13"
Cohesion: 0.23
Nodes (7): GBAPacketHandshake, GBAPacketPingPong, GBAPacketSIOMulti, GBAPacketSIONormal, GBAPacketTurbo, GBAPacketWelcome, GBATurboCallback

### Community 14 - "Community 14"
Cohesion: 0.18
Nodes (6): GBAGameEntry, GBAMenuItem, GBANetMode, get_time_us(), is_hold_spam_active(), speed_step_index()

### Community 15 - "Community 15"
Cohesion: 0.27
Nodes (9): GBAConfig, gba_config_get_default_path(), gba_config_load_defaults(), gba_config_load_file(), gba_config_save_file(), config_key_slot(), gba_key_for_sdl_key(), is_spam_mod_held() (+1 more)

### Community 17 - "Community 17"
Cohesion: 0.33
Nodes (8): gba_turbo_format_label(), GBAHUDState, draw_char(), draw_string(), gba_hud_draw(), gba_hud_init(), gba_hud_show_toast(), is_client_locked()

### Community 18 - "Community 18"
Cohesion: 0.20
Nodes (5): GBADiscoveredHost, current_time_ms(), gba_discovery_scan(), gba_discovery_start_beacon(), gba_discovery_stop_beacon()

## Knowledge Gaps
- **29 isolated node(s):** `Network`, `Combine`, `-emulatorDidUpdateTurboStatemultiplier`, `-emulatorDidConnectPeer`, `-emulatorDidDisconnect` (+24 more)
  These have ≤1 connection - possible missing edges. (Counts symbols only; 116 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **11 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `BridgeObserver` connect `Community 4` to `Community 2`, `Community 5`?**
  _High betweenness centrality (0.361) - this node is a cross-community bridge._
- **Are the 37 inferred relationships involving `main()` (e.g. with `gba_link_configure_socket()` and `gba_turbo_get_frame_us()`) actually correct?**
  _`main()` has 37 INFERRED edges - model-reasoned connections that need verification._
- **What connects `Network`, `Combine`, `-emulatorDidUpdateTurboStatemultiplier` to the rest of the system?**
  _29 weakly-connected nodes found - possible missing edges._
- **Should `Community 0` be split into smaller, more focused modules?**
  _Cohesion score 0.06820119352088662 - nodes in this community are weakly interconnected._
- **Why does `<EmulatorBridgeDelegate>` connect `Community 2` to `Community 4`?**
  _High betweenness centrality (0.355) - this node is a cross-community bridge._
- **Are the 3 inferred relationships involving `ContentView` (e.g. with `BonjourDiscovery` and `GameControllerManager`) actually correct?**
  _`ContentView` has 3 INFERRED edges - model-reasoned connections that need verification._
- **Should `Community 1` be split into smaller, more focused modules?**
  _Cohesion score 0.1 - nodes in this community are weakly interconnected._