#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

namespace rpg7 {

struct ModConfig {
    // Master switches
    bool enabled = true;
    bool enableDataPatch = true;
    bool enableHudTextPatch = true;
    bool enableCameraHook = true;
    bool enableDecapHook = true;
    bool enableUnlockHook = true;
    bool enableEquipHook = true;
    bool enableOverlay = true;
    bool enableSfx = true;

    // Input virtual-key codes & Director Hotkeys
    int vkPreviewFx = VK_F8;            // F8: Director preview (PGO-7V sight + fire recoil + blast FX)
    int vkToggleMod = VK_F9;            // F9: Toggle RPG-7 mod FX/overlay ON/OFF
    int vkReloadIni = VK_F10;           // F10: Live-reload rpg7_mod.ini without restarting

    // RPG-7V controls (research/controls_and_ads.md). Every default below is UNBOUND in all three
    // vanilla AOT3 key tables (data3.arc[1171..1173]); RMB/MMB/LMB stay vanilla unless noted.
    //   NOTE: J/H/K/U = vanilla keyboard camera look, N = EXMODE key, M = map, B = auto-avoid.
    int vkDrawToggleKey = '5';          // '5' (53): press = draw (full animation) / stow the RPG-7V
    int vkAimKey = VK_XBUTTON1;         // Mouse4 (5): aim through PGO-7V (ONLY when drawn)
    int vkAimAltKey = '6';              // '6' (54): keyboard alternative for aim (0 = none)
    int vkAltAimKey = VK_XBUTTON1;      // Legacy alias of vkAimKey (kept for existing log lines)
    bool aimToggleMode = false;         // 0 = hold to aim, 1 = press to toggle aim
    int vkFireKey = VK_XBUTTON2;        // Mouse5 (6): fire when drawn (hip or scoped)
    int vkFireAltKey = 0;               // Optional keyboard fire key (0 = none)
    bool fireKeyRequiresAim = false;    // 1 = Mouse5/keyboard fire only while scoped
    bool rmbTriggersAds = false;        // 0 = RMB 100% vanilla (Focus / aim anchor)
    bool mmbTriggersAds = false;        // 0 = MMB 100% vanilla (interact)
    bool lmbFiresWhenAiming = true;     // LMB fires while the PGO-7V scope is active
    bool maskLmbWhileAiming = true;     // Hide that LMB click from the game (no vanilla blade attack)
    bool requireBazookaDrawn = true;    // 1 = aim/fire keys do nothing while stowed; 0 = aim key quick-draws
    int vkNativeFire = 'R';             // Native AOT3 Thunder Spear key ('R' = KEY_ACT_PLAYER_EXTRA_ATK_03)
    bool nativeFireFallback = true;     // Tap native R on fire when no direct engine fire hook is bound
    int nativeFireHoldMs = 60;          // How long the injected R is held (>= 1 game frame)
    bool enableGamepadInput = true;     // XInput gamepad support (see Pad* masks)
    int padDrawButtons = 0x0300;        // LB+RB chord = draw/stow (all bits must be held)
    int padAimButtons = 0x0100;         // hold LB = aim (only when drawn; LB = vanilla lock-on)
    int padAimTrigger = 0;              // 0 = none, 1 = LT, 2 = RT (both are vanilla ODM/attack)
    int padFireButtons = 0x2000;        // B/Circle = fire when drawn (vanilla Thunder Spear button)
    int drawToggleMinIntervalMs = 350;  // Min time between two accepted draw/stow presses
    bool drawToggleDuringTransition = false; // 0 = ignore draw/stow presses while Drawing/Stowing
    int keyReleaseSettleMs = 45;        // A key counts as released only after being up this long (debounce)
    // Round 8: VKs hidden from the GAME (DirectInput) while the RPG is drawn (Drawing..Stowing), per press.
    // Default: LShift (vanilla 'move anchor' = ODM wire), Mouse4, Mouse5 (mod aim/fire; unbound in vanilla).
    int maskWhileDrawnVks[8] = {0x05, 0x06, 0, 0, 0, 0, 0, 0};
    int maskWhileDrawnCount = 2;
    // Round 9: while aiming / firing on the ground (channel 0 plays the aim or fire host), these movement VKs
    // are held back from the game; a key the game already saw down gets a release, a key still held when the
    // aim ends is pressed again for the game. 14000 is a vanilla locomotion-class stance (sec0 +0x30 bit 18).
    bool freezeMoveWhileAiming = true;
    int moveKeyVks[8] = {'W', 'A', 'S', 'D', 0, 0, 0, 0};
    int moveKeyCount = 4;
    // [Round 10] Game-thread engine locomotion lock during ground Aiming/Firing: zero input component
    // magnitude/active (I+0xD0 / I+0x182) and planar MoveCtrl velocity (M+0x170 / M+0x178, keeping Y).
    bool aimZeroMoveInput = true;
    bool aimZeroVelocity = true;
    // [Round 11] Hold the ground position (MoveCtrl +0x20 and locomotion target +0x70, X/Z only) while the RPG aim /
    // fire pose plays on the ground: the target kept running away at walking speed during aim (camera followed it).
    bool aimHoldPosition = true;

    // Bazooka Equip / Persistent In-Hand / Stow Timing & Behavior
    int drawAnimDurationMs = 550;       // Drawing -> Equipped transition duration (ms)
    int stowAnimDurationMs = 450;       // Stowing -> Stowed transition duration (ms)
    bool keepBazookaInHand = true;      // Persist M2600 bazooka attached in-hand while drawn
    bool hideBladesWhileEquipped = true;// Hide ODM blades while holding the RPG-7V

    // [Equip] engine integration (src/equip_engine.cpp, research/equip_hold_re.md)
    bool engineEquip = true;            // Attach M2600 in hands via engine AttachTS_Primary on draw
    bool setTsStatusFlag = false;       // Also hold engine status 0xB2 like action event 26 (untested side effects)
    bool suppressNativeTsDetach = true; // Keep RPG in hands when a native TS action ends (RestoreBlades hook)
    bool directEngineFire = true;       // Fire: rpg7::LaunchRpgRocket, then TryFireThunderSpear fallback
    bool drawDataPatch = true;          // equip_data_patch: draw action 14030 -> ground template class + neutral sec4 (round 8)
    uint32_t drawActionKey = 0xAC8CAFCEu;   // draw action (14030; equip_anim_manifest composed RPG draw, 0.90 s) 0 = none
    uint32_t aimActionKey = 0x7C509706u;    // aim action (14000; equip_anim_manifest RPG shoulder aim hold) 0 = none
    uint32_t aimExitActionKey = 0x000003E8u; // aim exit -> idle 10000 (only if channel 0 still plays the aim/draw host)
    uint32_t stowActionKey = 0;             // ActionData key played on stow (0 = none)
    int actionChannel = 0;              // Action channel for the above (0 = full body, as native TS)
    float actionBlend = 0.0f;           // StartAction blend (+0x0C); 0 = engine default
    int drawAttachDelayMs = 250;        // RPG appears in hands this long after draw starts (= draw G1A grab frame 15)
    int stowDetachDelayMs = 300;        // RPG disappears / blades return this long after stow starts
    bool aimStanceWindowPatch = true;   // unset aim action 14000 sec3 type-6 window (opens 2.17 s into aim)
    bool fireHostGroundClass = true;    // round 8: fire host 14010 sec0 class -> ground template
    bool aimDropFocusStatus = true;     // round 8: aim 14000 event 0x3B status 0x114 (TS focus) -> no-op
    bool frameTickHook = true;          // round 8b: TS-independent game-thread tick (HudMgr_Update via DataManager_Update)
    bool groundOnlyRpgActions = true;   // round 9/10: no draw/stow motion while channel 0 is not a ground stance (ODM, jump, fall)
    // [Round 10] Allow aiming (14000) and firing (14010) while airborne (ODM flight, jump, fall).
    bool airAim = true;
    bool airFire = true;
    int fireCooldownMs = 3000;          // Min time between two accepted RPG shots (reload); 0 = off
    int reaimAfterFireMs = 800;         // Re-play the aim action after a shot while still aiming (0 = off; = 14010 fire G1A length)
    int aimBlendInMs = 220;             // GetBazookaAimBlend() ramp-in (for camera/overlay)
    int aimBlendOutMs = 180;            // GetBazookaAimBlend() ramp-out
    // [Round 10] Character/mode draw validation, slot-drop abort, and other-ActionData telemetry
    bool validateActorBeforeDraw = true; // Refuse draw before hiding blades if mode/keys/weaponMgr invalid
    int attachRepairMaxCount = 3;        // Abort attach & restore blades after N slot drops within window (0 = off)
    int attachRepairWindowMs = 2000;     // Rolling window (ms) for AttachRepairMaxCount
    bool logOtherActionFiles = true;     // Log once per unpatched non-M0000 ActionData/ActionUnit file decrypted

    // Overlay / TikTok framing options
    bool showHudBadge = false;          // Tiny "РПГ-7В" in-hand marker bottom-right (0 = off, default)
    bool showToasts = true;             // Small top-center status toasts (F9/F10/stow); 0 = clean recording
    int drawHintMode = 1;               // Key hint on draw: 0 = off, 1 = first draw per session, 2 = every draw
    float drawHintSeconds = 3.5f;       // How long the draw hint stays before it fades
    int scopeFadeInMs = 140;            // PGO-7V scope fade-in AFTER the shoulder blend finished
    int scopeFadeOutMs = 90;            // PGO-7V scope fade-out on aim exit (starts immediately)
    int reticleStyle = 0;               // 0 = etched black (daylight PGO-7V), 1 = illuminated red
    float scopeRadius = 0.46f;          // Eyepiece radius as a fraction of the window height
    float scopeSurroundOpacity = 0.96f; // Eyecup darkness outside the eyepiece (0..1)
    float scopeLensTint = 0.06f;        // Subtle yellow-green PGO lens coating tint (0..0.3)
    float reticleOpacity = 0.95f;       // Reticle line opacity (0..1)

    // Camera ADS & Explosion Feel
    float adsFovScale = 0.58f;          // Smooth zoom factor while holding Aim (0.58 = ~1.72x PGO-7V zoom)
    float adsLerpSpeed = 10.5f;         // Legacy exponential ADS speed (used only when AdsEnterMs=0)
    int adsEnterMs = 300;               // FOV ease-in-out duration entering aim (starts with shoulder blend)
    int adsExitMs = 220;                // FOV ease-in-out duration leaving aim
    int shoulderBlendMs = -1;           // Shoulder pose blend before the scope fades in (-1 = [Equip] AimBlendInMs)
    float shakeStrength = 0.028f;       // Explosion camera shake amplitude in clip/view space
    float shakeDurationSec = 0.65f;     // Damped shockwave shake tail duration
    int hitstopMs = 65;                 // Dramatic impact slow-mo/hitstop window
    float hitstopTimeScale = 0.14f;     // Engine DeltaTime multiplier during hitstop
    float blastDelaySec = 0.42f;        // Fallback impact SFX/shake delay if no Titan decap event fires first
    // [Round 10] Pin main-scene camera eye offset in player frame while RPG aim is held (after entry blend)
    bool aimCameraPin = true;

    // Titan Head Decapitation & Combat Overdrive (RAM-patched + SetPartsModelGroupVisibility hook)
    bool forceHeadDecapitation = true;  // Hide Titan P_Head (0x5526a88f) + P_Face + P_Hair on nape break/kill
    bool decapTriggersImpactFx = true;  // Snap explosion shockwave/hitstop/SFX to exact Titan decap frame
    bool enableGoreHitVfx = true;       // Titan-hit gore on the 6 blasts: scaled HIT_BLOOD_DESTROY/KILL + BLOOD_STEAM_L + IMPACTWAVE_L
    bool selfBlastGuard = true; // own RPG blast never knocks the local player down
    bool unlockVanillaThunderSpears = false; // false: vanilla TS stay exactly as the game has them (locked in S1, normal stock/ammo); the RPG fires through its own path
    bool alwaysUnlockRpg7 = true;       // Unlock RPG-7V (Item 5 / feature 0x3E) in Season 1 Episode 1+ in RAM (zero save mutation)
    bool infiniteRpgAmmo = true;        // Keep live Item 5 rocket stock = 8 & set official battle infinite-TS flag (bit 50)
    bool infiniteAmmo = true;           // Legacy INI alias for infiniteRpgAmmo

    uint16_t blastDamage = 34463;       // 0x869F — AOT3 instant-kill execution power
    uint32_t blastBreakDamage = 34463;
    float blastBlowPower = 14.0f;       // Vanilla Thunder Spear = 14.0f (24 knocked the shooter down, test 4)
    float blastLaunchPower = 25.0f;     // Vanilla Thunder Spear = 25.0f (45 knocked the shooter down, test 4)
    float blastPartMult = 10.0f;        // Vanilla Thunder Spear = 1.5f
    float rocketStartSpeed = 58.33f;    // raw +0x60: cm per 60-fps frame (58.33 = 35 m/s). Vanilla 10 (6 m/s)
    float rocketMaxSpeed = 180.0f;      // raw +0xF0/+0xF4: NOT a speed cap - homing turn-rate lerp (vanilla 20/28)
    float rocketAccel = 0.1944f;        // [Combat] Agent C: raw +0x6C, cm/frame^2 @60 fps, uncapped (vanilla 5.0)
    float rocketLifetimeSec = 5.0f;     // [Combat] Agent C: raw +0x30 = sec*60 frames (vanilla 2.0 s)
    bool rocketHoming = false;          // [Combat] Agent C: false = homing window raw +0xFC zeroed (straight flight)
    bool rocketAimToCrosshair = true;   // [Combat] Agent C: re-orient the player's rocket at spawn to the screen centre
    float rocketAimDistanceM = 300.0f;  // [Combat] Agent C: aim-point depth when no titan is on the crosshair ray
    float explosionVfxScale = 2.35f;    // Vanilla = 1.0f -> massive fireball + shockwave ring
    float blastRadiusLarge = 2250.0f;   // Vanilla c[63] = 1500 cm (x1.5; crosshair aim makes huge spheres unnecessary)
    float blastRadiusWave  = 2250.0f;   // Vanilla c[41] = 1500 cm (x1.5)
    float blastRadiusMed   = 750.0f;    // Vanilla c[1]  =  500 cm (x1.5)
    float blastRadiusSmall = 450.0f;    // Vanilla c[61] =  300 cm (x1.5)
    bool decapRequiresRpgShot = true;   // [Combat] head burst only within DecapLaunchWindowSec of a detected RPG/TS launch
    float decapLaunchWindowSec = 8.0f;  //          (fail-open until the first launch of the session is detected)
    bool rpgInstantFire = true;         // [Combat] Agent C: TS fire actions spawn the rocket at 0.05 s (no aim-hold slow-mo)
    bool rpgFireHostAction = true;      // [Combat] Agent C: rocket row on Agent A's fire host 14010; FxLaunch queues 14010
    bool rpgKillOnDecap = true;         // [Combat] Agent C: RPG blast on the decap target is a nape-kill hit (titan dies)

    // [Fx] data0[246] EffectDef patch (decrypt_hook, research/explosion_fx.md). Effect args = data0[248] indices.
    bool fxEnableEffectTable = true;    // Master switch for the EffectDef scale/retarget/gore-row patch
    float fxFireballScale = 1.2f;       // 0x2E0/0x3A3 RAISOU explosion (installed VFX preset fireball)
    uint32_t fxLayerEffect = 0x3CF;     // 0x193 HIT_RAISOU -> layer (0x3CF GIMMICK_AIRSHIP_BLAST; 0 = vanilla)
    float fxLayerScale = 1.0f;
    uint32_t fxShockwaveEffect = 0x31D; // 0x36C RAISOU_IMPACT -> 0x31D HIT_IMPACTWAVE_L (0 = vanilla)
    float fxShockwaveScale = 3.0f;
    uint32_t fxGroundEffect = 0x1E2;    // 0x36D RAISOU_IMPACT_GROUND -> 0x1E2 ROCK_GROUND_EXPLOSION (0 = vanilla)
    float fxGroundScale = 1.5f;
    float fxTrailScale = 1.3f;          // 0x36B rocket smoke trail
    float fxMuzzleScale = 0.25f;        // 0x2DE launch muzzle/backblast
    float fxGoreScale = 3.0f;           // Titan-hit HIT_BLOOD_DESTROY/KILL copies (free rows 0x4A2/0x4A3)
    float fxSteamScale = 2.5f;          // Titan-hit ACTION_BLOOD_STEAM_L copy (free row 0x4A4)

    // Audio
    float sfxVolume = 0.92f;            // 0.0 .. 1.5
    bool useCombinedFireBlastSfx = false;
    float aimEnterSfxVolume = 0.45f;    // Shoulder/latch foley when entering aim (Draw clip, 0 = off)
    float aimExitSfxVolume = 0.30f;     // Lowering foley when leaving aim (Stow clip, 0 = off)
    // Event-driven FX / procedural sound (Agent B, round 3)
    float launchVolume = 1.0f;          // Launch (booster crack + motor whoosh)
    float blastVolume = 1.0f;           // Layered explosion (crack/boom/debris/tail)
    float killVolume = 0.9f;            // Titan kill gore + steam
    float scopeSfxVolume = 0.8f;        // Scope in/out clicks (replaces Aim*SfxVolume foley)
    float reloadVolume = 0.9f;          // Reload clunk (event hook only)
    bool soundSpeedDelay = true;        // Delay far blasts by distance / 343 m/s
    int maxSoundDelayMs = 700;          // Cap for that delay
    int launchFallbackMs = 900;         // No engine launch signal after a fire request -> play launch FX anyway
    int detonationFallbackMs = 3000;    // No detonation event after launch -> play explosion anyway
    float defaultBlastDistanceM = 60.0f;// Distance used when positions are unknown
    float worldUnitsPerMeter = 0.0f;    // 0 = auto-detect (cm vs m) from rocket speed
    // Camera polish
    float recoilPitch = 1.0f;           // Launch recoil kick strength (0 = off)
    bool killCam = true;                // Slow-mo kill-cam on titan kill
    float killCamTimeScale = 0.35f;     // DeltaTime multiplier during the kill-cam hold
    int killCamHoldMs = 600;
    int killCamRampInMs = 80;
    int killCamRampOutMs = 350;
    float killCamFovPunch = 0.06f;      // Brief FOV narrowing during kill-cam (fraction)
    int killCamCooldownMs = 4000;
    float shakeRangeM = 120.0f;         // Distance at which blast shake falls to ~1/3
    // Overlay polish
    float flashMaxAlpha = 0.55f;        // Warm-white full-screen flash for close blasts (0 = off)
    float flashRangeM = 45.0f;          // Flash fades out by this distance
    float scopeShake = 1.0f;            // Reticle/scope shake with recoil + blast (0 = off)
    // [PauseMenu] begin -- pause_menu.cpp (research/pause_menu_re.md); additive block, owner: pause-menu agent
    bool pauseMenuToggle = true;        // Native "Мод РПГ-7: ВКЛ/ВЫКЛ" row in the Esc menu (+ fallback panel)
    bool pauseMenuPanel = true;         // Overlay panel while the pause menu is open but has no free row slot
    bool pauseMenuSfx = true;           // Play the game's own menu "decide" sound on toggle
    int pauseMenuLabelLang = 0;         // 0 = auto (Cyrillic menu font -> Russian), 1 = Russian, 2 = English
    float pauseMenuPanelRight = 0.965f; // Fallback panel right edge (fraction of client width)
    float pauseMenuPanelTop = 0.055f;   // Fallback panel top edge (fraction of client height)
    // [PauseMenu] end

    // [Round 10] Debug / diagnostics
    bool actionTrace = false;           // [Debug] ActionTrace: log player action-controller transitions (0 = off)

    // Resolved module-relative paths (never dependent on CWD!)
    std::wstring gameDir;
    std::wstring sfxDir;
    std::wstring iniPath;
};

inline ModConfig& GetConfig() {
    static ModConfig g_cfg;
    return g_cfg;
}

inline bool DirectoryExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

inline bool FileExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

inline float ReadIniFloat(const wchar_t* sec, const wchar_t* key, float defVal, const wchar_t* iniPath) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(sec, key, L"", buf, 64, iniPath);
    if (buf[0] == L'\0') return defVal;
    return static_cast<float>(_wtof(buf));
}

inline int ReadIniInt(const wchar_t* sec, const wchar_t* key, int defVal, const wchar_t* iniPath) {
    return GetPrivateProfileIntW(sec, key, defVal, iniPath);
}

inline bool ReadIniBool(const wchar_t* sec, const wchar_t* key, bool defVal, const wchar_t* iniPath) {
    return GetPrivateProfileIntW(sec, key, defVal ? 1 : 0, iniPath) != 0;
}

// Unsigned 32-bit INI value; base auto-detected ("0xAC8CAFCE" hex, "123" decimal, "0" = off).
inline uint32_t ReadIniU32(const wchar_t* sec, const wchar_t* key, uint32_t defVal, const wchar_t* iniPath) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(sec, key, L"", buf, 64, iniPath);
    if (buf[0] == L'\0') return defVal;
    return static_cast<uint32_t>(wcstoul(buf, nullptr, 0));
}

inline void LoadConfigFromIni(const std::wstring& iniPath, ModConfig& cfg) {
    const wchar_t* p = iniPath.c_str();
    ModConfig def{}; // Always fall back to clean defaults on live reload!

    cfg.enabled                 = ReadIniBool(L"General", L"Enabled", def.enabled, p);
    cfg.enableDataPatch         = ReadIniBool(L"General", L"EnableDataPatch", def.enableDataPatch, p);
    cfg.enableHudTextPatch      = ReadIniBool(L"General", L"EnableHudTextPatch", def.enableHudTextPatch, p);
    cfg.enableCameraHook        = ReadIniBool(L"General", L"EnableCameraHook", def.enableCameraHook, p);
    cfg.enableDecapHook         = ReadIniBool(L"General", L"EnableDecapHook", def.enableDecapHook, p);
    cfg.enableUnlockHook        = ReadIniBool(L"General", L"EnableUnlockHook", def.enableUnlockHook, p);
    cfg.enableEquipHook         = ReadIniBool(L"General", L"EnableEquipHook", def.enableEquipHook, p);
    cfg.enableOverlay           = ReadIniBool(L"General", L"EnableOverlay", def.enableOverlay, p);
    cfg.enableSfx               = ReadIniBool(L"General", L"EnableSfx", def.enableSfx, p);

    cfg.vkPreviewFx             = ReadIniInt(L"Input", L"PreviewKeyVK", def.vkPreviewFx, p);
    cfg.vkToggleMod             = ReadIniInt(L"Input", L"ToggleKeyVK", def.vkToggleMod, p);
    cfg.vkReloadIni             = ReadIniInt(L"Input", L"ReloadConfigKeyVK", def.vkReloadIni, p);
    cfg.vkDrawToggleKey         = ReadIniInt(L"Input", L"DrawToggleKeyVK", def.vkDrawToggleKey, p);
    cfg.vkAimKey                = ReadIniInt(L"Input", L"AimKeyVK", def.vkAimKey, p);
    cfg.vkAimAltKey             = ReadIniInt(L"Input", L"AimAltKeyVK", def.vkAimAltKey, p);
    cfg.vkAltAimKey             = cfg.vkAimKey;
    cfg.aimToggleMode           = ReadIniBool(L"Input", L"AimToggleMode", def.aimToggleMode, p);
    cfg.vkFireKey               = ReadIniInt(L"Input", L"FireKeyVK", def.vkFireKey, p);
    cfg.vkFireAltKey            = ReadIniInt(L"Input", L"FireAltKeyVK", def.vkFireAltKey, p);
    cfg.fireKeyRequiresAim      = ReadIniBool(L"Input", L"FireKeyRequiresAim", def.fireKeyRequiresAim, p);
    cfg.rmbTriggersAds          = ReadIniBool(L"Input", L"RmbTriggersAds", def.rmbTriggersAds, p);
    cfg.mmbTriggersAds          = ReadIniBool(L"Input", L"MmbTriggersAds", def.mmbTriggersAds, p);
    cfg.lmbFiresWhenAiming      = ReadIniBool(L"Input", L"LmbFiresWhenAiming", def.lmbFiresWhenAiming, p);
    cfg.maskLmbWhileAiming      = ReadIniBool(L"Input", L"MaskLmbWhileAiming", def.maskLmbWhileAiming, p);
    cfg.requireBazookaDrawn     = ReadIniBool(L"Input", L"RequireBazookaDrawn", def.requireBazookaDrawn, p);
    cfg.vkNativeFire            = ReadIniInt(L"Input", L"NativeFireKeyVK", def.vkNativeFire, p);
    cfg.nativeFireFallback      = ReadIniBool(L"Input", L"NativeFireFallback", def.nativeFireFallback, p);
    cfg.nativeFireHoldMs        = std::clamp(ReadIniInt(L"Input", L"NativeFireHoldMs", def.nativeFireHoldMs, p), 20, 250);
    cfg.enableGamepadInput      = ReadIniBool(L"Input", L"EnableGamepadInput", def.enableGamepadInput, p);
    cfg.padDrawButtons          = ReadIniInt(L"Input", L"PadDrawButtons", def.padDrawButtons, p) & 0xFFFF;
    cfg.padAimButtons           = ReadIniInt(L"Input", L"PadAimButtons", def.padAimButtons, p) & 0xFFFF;
    cfg.padAimTrigger           = std::clamp(ReadIniInt(L"Input", L"PadAimTrigger", def.padAimTrigger, p), 0, 2);
    cfg.padFireButtons          = ReadIniInt(L"Input", L"PadFireButtons", def.padFireButtons, p) & 0xFFFF;
    cfg.drawToggleMinIntervalMs = std::clamp(ReadIniInt(L"Input", L"DrawToggleMinIntervalMs", def.drawToggleMinIntervalMs, p), 0, 3000);
    cfg.drawToggleDuringTransition = ReadIniBool(L"Input", L"DrawToggleDuringTransition", def.drawToggleDuringTransition, p);
    cfg.keyReleaseSettleMs      = std::clamp(ReadIniInt(L"Input", L"KeyReleaseSettleMs", def.keyReleaseSettleMs, p), 0, 500);
    {
        // MaskWhileDrawnVKs: comma/space separated VK codes (decimal or 0x hex), max 8; empty or 0 = none.
        wchar_t buf[128] = {};
        GetPrivateProfileStringW(L"Input", L"MaskWhileDrawnVKs", L"\x01", buf, 128, p);
        if (buf[0] == L'\x01' && buf[1] == 0) {
            for (int i = 0; i < 8; ++i) cfg.maskWhileDrawnVks[i] = def.maskWhileDrawnVks[i];
            cfg.maskWhileDrawnCount = def.maskWhileDrawnCount;
        } else {
            int n = 0;
            const wchar_t* q = buf;
            while (*q && n < 8) {
                while (*q == L' ' || *q == L',' || *q == L'\t' || *q == L';') ++q;
                if (!*q) break;
                wchar_t* end = nullptr;
                const long v = std::wcstol(q, &end, 0);
                if (end == q) break;
                if (v > 0 && v <= 0xFE) cfg.maskWhileDrawnVks[n++] = static_cast<int>(v);
                q = end;
            }
            for (int i = n; i < 8; ++i) cfg.maskWhileDrawnVks[i] = 0;
            cfg.maskWhileDrawnCount = n;
        }
    }
    cfg.freezeMoveWhileAiming   = ReadIniBool(L"Input", L"FreezeMoveWhileAiming", def.freezeMoveWhileAiming, p);
    {
        // [Round 9] MoveKeyVKs: same list syntax as MaskWhileDrawnVKs; missing key = default W,A,S,D.
        wchar_t buf[128] = {};
        GetPrivateProfileStringW(L"Input", L"MoveKeyVKs", L"\x01", buf, 128, p);
        if (buf[0] == L'\x01' && buf[1] == 0) {
            for (int i = 0; i < 8; ++i) cfg.moveKeyVks[i] = def.moveKeyVks[i];
            cfg.moveKeyCount = def.moveKeyCount;
        } else {
            int n = 0;
            const wchar_t* q = buf;
            while (*q && n < 8) {
                while (*q == L' ' || *q == L',' || *q == L'\t' || *q == L';') ++q;
                if (!*q) break;
                wchar_t* end = nullptr;
                const long v = std::wcstol(q, &end, 0);
                if (end == q) break;
                if (v > 0 && v <= 0xFE) cfg.moveKeyVks[n++] = static_cast<int>(v);
                q = end;
            }
            for (int i = n; i < 8; ++i) cfg.moveKeyVks[i] = 0;
            cfg.moveKeyCount = n;
        }
    }
    // [Round 10] AimLock engine locomotion lock
    cfg.aimZeroMoveInput        = ReadIniBool(L"Input", L"AimZeroMoveInput", def.aimZeroMoveInput, p);
    cfg.aimZeroVelocity         = ReadIniBool(L"Input", L"AimZeroVelocity", def.aimZeroVelocity, p);
    cfg.aimHoldPosition         = ReadIniBool(L"Input", L"AimHoldPosition", def.aimHoldPosition, p);

    // Support reading equip timing/behavior from [Input] (default) with optional [Equip] override
    const int drawMsIn          = ReadIniInt(L"Input", L"DrawAnimDurationMs", def.drawAnimDurationMs, p);
    const int stowMsIn          = ReadIniInt(L"Input", L"StowAnimDurationMs", def.stowAnimDurationMs, p);
    const bool keepInHandIn     = ReadIniBool(L"Input", L"KeepBazookaInHand", def.keepBazookaInHand, p);
    const bool hideBladesIn     = ReadIniBool(L"Input", L"HideBladesWhileEquipped", def.hideBladesWhileEquipped, p);
    cfg.drawAnimDurationMs      = std::clamp(ReadIniInt(L"Equip", L"DrawAnimDurationMs", drawMsIn, p), 50, 5000);
    cfg.stowAnimDurationMs      = std::clamp(ReadIniInt(L"Equip", L"StowAnimDurationMs", stowMsIn, p), 50, 5000);
    cfg.keepBazookaInHand       = ReadIniBool(L"Equip", L"KeepBazookaInHand", keepInHandIn, p);
    cfg.hideBladesWhileEquipped = ReadIniBool(L"Equip", L"HideBladesWhileEquipped", hideBladesIn, p);
    cfg.engineEquip             = ReadIniBool(L"Equip", L"EngineEquip", def.engineEquip, p);
    cfg.setTsStatusFlag         = ReadIniBool(L"Equip", L"SetTsStatusFlag", def.setTsStatusFlag, p);
    cfg.suppressNativeTsDetach  = ReadIniBool(L"Equip", L"SuppressNativeTsDetach", def.suppressNativeTsDetach, p);
    cfg.directEngineFire        = ReadIniBool(L"Equip", L"DirectEngineFire", def.directEngineFire, p);
    cfg.drawDataPatch           = ReadIniBool(L"Equip", L"DrawDataPatch", def.drawDataPatch, p);
    cfg.drawActionKey           = ReadIniU32(L"Equip", L"DrawActionKey", def.drawActionKey, p);
    cfg.aimActionKey            = ReadIniU32(L"Equip", L"AimActionKey", def.aimActionKey, p);
    cfg.aimExitActionKey        = ReadIniU32(L"Equip", L"AimExitActionKey", def.aimExitActionKey, p);
    cfg.stowActionKey           = ReadIniU32(L"Equip", L"StowActionKey", def.stowActionKey, p);
    cfg.actionChannel           = std::clamp(ReadIniInt(L"Equip", L"ActionChannel", def.actionChannel, p), 0, 3);
    cfg.actionBlend             = std::clamp(ReadIniFloat(L"Equip", L"ActionBlend", def.actionBlend, p), 0.0f, 120.0f);
    cfg.drawAttachDelayMs       = std::clamp(ReadIniInt(L"Equip", L"DrawAttachDelayMs", def.drawAttachDelayMs, p), 0, 5000);
    cfg.stowDetachDelayMs       = std::clamp(ReadIniInt(L"Equip", L"StowDetachDelayMs", def.stowDetachDelayMs, p), 0, 5000);
    cfg.aimStanceWindowPatch    = ReadIniBool(L"Equip", L"AimStanceWindowPatch", def.aimStanceWindowPatch, p);
    cfg.fireHostGroundClass     = ReadIniBool(L"Equip", L"FireHostGroundClass", def.fireHostGroundClass, p);
    cfg.aimDropFocusStatus      = ReadIniBool(L"Equip", L"AimDropFocusStatus", def.aimDropFocusStatus, p);
    cfg.frameTickHook           = ReadIniBool(L"Equip", L"FrameTickHook", def.frameTickHook, p);
    cfg.groundOnlyRpgActions    = ReadIniBool(L"Equip", L"GroundOnlyRpgActions", def.groundOnlyRpgActions, p);
    // [Round 10] Air aim/fire default ON even when an older INI carries GroundOnlyRpgActions=1.
    cfg.airAim                  = ReadIniBool(L"Equip", L"AirAim", def.airAim, p);
    cfg.airFire                 = ReadIniBool(L"Equip", L"AirFire", def.airFire, p);
    cfg.fireCooldownMs          = std::clamp(ReadIniInt(L"Equip", L"FireCooldownMs", def.fireCooldownMs, p), 0, 30000);
    cfg.reaimAfterFireMs        = std::clamp(ReadIniInt(L"Equip", L"ReaimAfterFireMs", def.reaimAfterFireMs, p), 0, 10000);
    cfg.aimBlendInMs            = std::clamp(ReadIniInt(L"Equip", L"AimBlendInMs", def.aimBlendInMs, p), 0, 3000);
    cfg.aimBlendOutMs           = std::clamp(ReadIniInt(L"Equip", L"AimBlendOutMs", def.aimBlendOutMs, p), 0, 3000);
    // [Round 10] Character/mode draw validation, slot-drop abort, and other-ActionData telemetry
    cfg.validateActorBeforeDraw = ReadIniBool(L"Equip", L"ValidateActorBeforeDraw", def.validateActorBeforeDraw, p);
    cfg.attachRepairMaxCount    = std::clamp(ReadIniInt(L"Equip", L"AttachRepairMaxCount", def.attachRepairMaxCount, p), 0, 20);
    cfg.attachRepairWindowMs    = std::clamp(ReadIniInt(L"Equip", L"AttachRepairWindowMs", def.attachRepairWindowMs, p), 200, 30000);
    cfg.logOtherActionFiles     = ReadIniBool(L"Equip", L"LogOtherActionFiles", def.logOtherActionFiles, p);

    cfg.showHudBadge            = ReadIniBool(L"Overlay", L"ShowHudBadge", def.showHudBadge, p);
    cfg.showToasts              = ReadIniBool(L"Overlay", L"ShowToasts", def.showToasts, p);
    cfg.drawHintMode            = std::clamp(ReadIniInt(L"Overlay", L"DrawHint", def.drawHintMode, p), 0, 2);
    cfg.drawHintSeconds         = std::clamp(ReadIniFloat(L"Overlay", L"DrawHintSeconds", def.drawHintSeconds, p), 0.5f, 15.0f);
    cfg.scopeFadeInMs           = std::clamp(ReadIniInt(L"Overlay", L"ScopeFadeInMs", def.scopeFadeInMs, p), 0, 2000);
    cfg.scopeFadeOutMs          = std::clamp(ReadIniInt(L"Overlay", L"ScopeFadeOutMs", def.scopeFadeOutMs, p), 0, 2000);
    cfg.reticleStyle            = std::clamp(ReadIniInt(L"Overlay", L"ReticleStyle", def.reticleStyle, p), 0, 1);
    cfg.scopeRadius             = std::clamp(ReadIniFloat(L"Overlay", L"ScopeRadius", def.scopeRadius, p), 0.25f, 0.70f);
    cfg.scopeSurroundOpacity    = std::clamp(ReadIniFloat(L"Overlay", L"ScopeSurroundOpacity", def.scopeSurroundOpacity, p), 0.0f, 1.0f);
    cfg.scopeLensTint           = std::clamp(ReadIniFloat(L"Overlay", L"ScopeLensTint", def.scopeLensTint, p), 0.0f, 0.3f);
    cfg.reticleOpacity          = std::clamp(ReadIniFloat(L"Overlay", L"ReticleOpacity", def.reticleOpacity, p), 0.1f, 1.0f);

    cfg.adsFovScale             = ReadIniFloat(L"Camera", L"AdsFovScale", def.adsFovScale, p);
    cfg.adsLerpSpeed            = ReadIniFloat(L"Camera", L"AdsLerpSpeed", def.adsLerpSpeed, p);
    cfg.adsEnterMs              = std::clamp(ReadIniInt(L"Camera", L"AdsEnterMs", def.adsEnterMs, p), 0, 3000);
    cfg.adsExitMs               = std::clamp(ReadIniInt(L"Camera", L"AdsExitMs", def.adsExitMs, p), 0, 3000);
    cfg.shoulderBlendMs         = std::clamp(ReadIniInt(L"Camera", L"ShoulderBlendMs", def.shoulderBlendMs, p), -1, 3000);
    cfg.shakeStrength           = ReadIniFloat(L"Camera", L"ShakeStrength", def.shakeStrength, p);
    cfg.shakeDurationSec        = ReadIniFloat(L"Camera", L"ShakeDurationSec", def.shakeDurationSec, p);
    cfg.hitstopMs               = ReadIniInt(L"Camera", L"HitstopMs", def.hitstopMs, p);
    cfg.hitstopTimeScale        = ReadIniFloat(L"Camera", L"HitstopTimeScale", def.hitstopTimeScale, p);
    cfg.blastDelaySec           = ReadIniFloat(L"Camera", L"BlastDelaySec", def.blastDelaySec, p);
    // [Round 10]
    cfg.aimCameraPin            = ReadIniBool(L"Camera", L"AimCameraPin", def.aimCameraPin, p);

    cfg.forceHeadDecapitation   = ReadIniBool(L"Combat", L"ForceHeadDecapitation", def.forceHeadDecapitation, p);
    cfg.decapTriggersImpactFx   = ReadIniBool(L"Combat", L"DecapTriggersImpactFx", def.decapTriggersImpactFx, p);
    cfg.enableGoreHitVfx        = ReadIniBool(L"Combat", L"EnableGoreHitVfx", def.enableGoreHitVfx, p);
    cfg.selfBlastGuard = ReadIniBool(L"Combat", L"SelfBlastGuard", def.selfBlastGuard, p);
    cfg.unlockVanillaThunderSpears = ReadIniBool(L"Combat", L"UnlockVanillaThunderSpears", def.unlockVanillaThunderSpears, p);
    cfg.alwaysUnlockRpg7        = ReadIniBool(L"Combat", L"AlwaysUnlockRpg7", def.alwaysUnlockRpg7, p);
    cfg.infiniteAmmo            = ReadIniBool(L"Combat", L"InfiniteAmmo", def.infiniteAmmo, p);
    cfg.infiniteRpgAmmo         = ReadIniBool(L"Combat", L"InfiniteRpgAmmo", cfg.infiniteAmmo, p);

    cfg.blastDamage             = static_cast<uint16_t>(ReadIniInt(L"Combat", L"BlastDamage", def.blastDamage, p));
    cfg.blastBreakDamage        = static_cast<uint32_t>(ReadIniInt(L"Combat", L"BlastBreakDamage", static_cast<int>(def.blastBreakDamage), p));
    cfg.blastBlowPower          = ReadIniFloat(L"Combat", L"BlastBlowPower", def.blastBlowPower, p);
    cfg.blastLaunchPower        = ReadIniFloat(L"Combat", L"BlastLaunchPower", def.blastLaunchPower, p);
    cfg.blastPartMult           = ReadIniFloat(L"Combat", L"BlastPartMult", def.blastPartMult, p);
    cfg.rocketStartSpeed        = ReadIniFloat(L"Combat", L"RocketStartSpeed", def.rocketStartSpeed, p);
    cfg.rocketMaxSpeed          = ReadIniFloat(L"Combat", L"RocketMaxSpeed", def.rocketMaxSpeed, p);
    cfg.rocketAccel             = std::clamp(ReadIniFloat(L"Combat", L"RocketAccel", def.rocketAccel, p), 0.0f, 20.0f);
    cfg.rocketLifetimeSec       = std::clamp(ReadIniFloat(L"Combat", L"RocketLifetimeSec", def.rocketLifetimeSec, p), 0.5f, 20.0f);
    cfg.rocketHoming            = ReadIniBool(L"Combat", L"RocketHoming", def.rocketHoming, p);
    cfg.rocketAimToCrosshair    = ReadIniBool(L"Combat", L"RocketAimToCrosshair", def.rocketAimToCrosshair, p);
    cfg.rocketAimDistanceM      = std::clamp(ReadIniFloat(L"Combat", L"RocketAimDistanceM", def.rocketAimDistanceM, p), 20.0f, 2000.0f);
    cfg.explosionVfxScale       = ReadIniFloat(L"Combat", L"ExplosionVfxScale", def.explosionVfxScale, p);
    cfg.blastRadiusLarge        = ReadIniFloat(L"Combat", L"BlastRadiusLarge", def.blastRadiusLarge, p);
    cfg.blastRadiusWave         = ReadIniFloat(L"Combat", L"BlastRadiusWave", def.blastRadiusWave, p);
    cfg.blastRadiusMed          = ReadIniFloat(L"Combat", L"BlastRadiusMed", def.blastRadiusMed, p);
    cfg.blastRadiusSmall        = ReadIniFloat(L"Combat", L"BlastRadiusSmall", def.blastRadiusSmall, p);
    cfg.decapRequiresRpgShot    = ReadIniBool(L"Combat", L"DecapRequiresRpgShot", def.decapRequiresRpgShot, p);
    cfg.decapLaunchWindowSec    = std::clamp(ReadIniFloat(L"Combat", L"DecapLaunchWindowSec", def.decapLaunchWindowSec, p), 0.5f, 60.0f);
    cfg.rpgInstantFire          = ReadIniBool(L"Combat", L"RpgInstantFire", def.rpgInstantFire, p);
    cfg.rpgFireHostAction       = ReadIniBool(L"Combat", L"RpgFireHostAction", def.rpgFireHostAction, p);
    cfg.rpgKillOnDecap          = ReadIniBool(L"Combat", L"RpgKillOnDecap", def.rpgKillOnDecap, p);

    cfg.fxEnableEffectTable     = ReadIniBool(L"Fx", L"EnableEffectTable", def.fxEnableEffectTable, p);
    cfg.fxFireballScale         = std::clamp(ReadIniFloat(L"Fx", L"FireballScale", def.fxFireballScale, p), 0.1f, 8.0f);
    cfg.fxLayerEffect           = ReadIniU32(L"Fx", L"LayerEffect", def.fxLayerEffect, p);
    cfg.fxLayerScale            = std::clamp(ReadIniFloat(L"Fx", L"LayerScale", def.fxLayerScale, p), 0.1f, 8.0f);
    cfg.fxShockwaveEffect       = ReadIniU32(L"Fx", L"ShockwaveEffect", def.fxShockwaveEffect, p);
    cfg.fxShockwaveScale        = std::clamp(ReadIniFloat(L"Fx", L"ShockwaveScale", def.fxShockwaveScale, p), 0.1f, 8.0f);
    cfg.fxGroundEffect          = ReadIniU32(L"Fx", L"GroundEffect", def.fxGroundEffect, p);
    cfg.fxGroundScale           = std::clamp(ReadIniFloat(L"Fx", L"GroundScale", def.fxGroundScale, p), 0.1f, 8.0f);
    cfg.fxTrailScale            = std::clamp(ReadIniFloat(L"Fx", L"TrailScale", def.fxTrailScale, p), 0.1f, 8.0f);
    cfg.fxMuzzleScale           = std::clamp(ReadIniFloat(L"Fx", L"MuzzleScale", def.fxMuzzleScale, p), 0.1f, 8.0f);
    cfg.fxGoreScale             = std::clamp(ReadIniFloat(L"Fx", L"GoreScale", def.fxGoreScale, p), 0.1f, 8.0f);
    cfg.fxSteamScale            = std::clamp(ReadIniFloat(L"Fx", L"SteamScale", def.fxSteamScale, p), 0.1f, 8.0f);

    cfg.sfxVolume               = ReadIniFloat(L"Audio", L"Volume", def.sfxVolume, p);
    cfg.useCombinedFireBlastSfx = ReadIniBool(L"Audio", L"UseCombinedFireBlastSfx", def.useCombinedFireBlastSfx, p);
    cfg.aimEnterSfxVolume       = std::clamp(ReadIniFloat(L"Audio", L"AimEnterSfxVolume", def.aimEnterSfxVolume, p), 0.0f, 1.5f);
    cfg.aimExitSfxVolume        = std::clamp(ReadIniFloat(L"Audio", L"AimExitSfxVolume", def.aimExitSfxVolume, p), 0.0f, 1.5f);
    cfg.launchVolume            = std::clamp(ReadIniFloat(L"Audio", L"LaunchVolume", def.launchVolume, p), 0.0f, 2.0f);
    cfg.blastVolume             = std::clamp(ReadIniFloat(L"Audio", L"BlastVolume", def.blastVolume, p), 0.0f, 2.0f);
    cfg.killVolume              = std::clamp(ReadIniFloat(L"Audio", L"KillVolume", def.killVolume, p), 0.0f, 2.0f);
    cfg.scopeSfxVolume          = std::clamp(ReadIniFloat(L"Audio", L"ScopeVolume", def.scopeSfxVolume, p), 0.0f, 2.0f);
    cfg.reloadVolume            = std::clamp(ReadIniFloat(L"Audio", L"ReloadVolume", def.reloadVolume, p), 0.0f, 2.0f);
    cfg.soundSpeedDelay         = ReadIniBool(L"Audio", L"SoundSpeedDelay", def.soundSpeedDelay, p);
    cfg.maxSoundDelayMs         = std::clamp(ReadIniInt(L"Audio", L"MaxSoundDelayMs", def.maxSoundDelayMs, p), 0, 3000);
    cfg.launchFallbackMs        = std::clamp(ReadIniInt(L"Audio", L"LaunchFallbackMs", def.launchFallbackMs, p), 0, 5000);
    cfg.detonationFallbackMs    = std::clamp(ReadIniInt(L"Audio", L"DetonationFallbackMs", def.detonationFallbackMs, p), 0, 15000);
    cfg.defaultBlastDistanceM   = std::clamp(ReadIniFloat(L"Audio", L"DefaultBlastDistanceM", def.defaultBlastDistanceM, p), 1.0f, 2000.0f);
    cfg.worldUnitsPerMeter      = std::clamp(ReadIniFloat(L"Audio", L"WorldUnitsPerMeter", def.worldUnitsPerMeter, p), 0.0f, 1000.0f);

    cfg.recoilPitch             = std::clamp(ReadIniFloat(L"Camera", L"RecoilPitch", def.recoilPitch, p), 0.0f, 3.0f);
    cfg.killCam                 = ReadIniBool(L"Camera", L"KillCam", def.killCam, p);
    cfg.killCamTimeScale        = std::clamp(ReadIniFloat(L"Camera", L"KillCamTimeScale", def.killCamTimeScale, p), 0.05f, 1.0f);
    cfg.killCamHoldMs           = std::clamp(ReadIniInt(L"Camera", L"KillCamHoldMs", def.killCamHoldMs, p), 0, 3000);
    cfg.killCamRampInMs         = std::clamp(ReadIniInt(L"Camera", L"KillCamRampInMs", def.killCamRampInMs, p), 0, 1000);
    cfg.killCamRampOutMs        = std::clamp(ReadIniInt(L"Camera", L"KillCamRampOutMs", def.killCamRampOutMs, p), 0, 2000);
    cfg.killCamFovPunch         = std::clamp(ReadIniFloat(L"Camera", L"KillCamFovPunch", def.killCamFovPunch, p), 0.0f, 0.3f);
    cfg.killCamCooldownMs       = std::clamp(ReadIniInt(L"Camera", L"KillCamCooldownMs", def.killCamCooldownMs, p), 0, 60000);
    cfg.shakeRangeM             = std::clamp(ReadIniFloat(L"Camera", L"ShakeRangeM", def.shakeRangeM, p), 5.0f, 2000.0f);

    cfg.flashMaxAlpha           = std::clamp(ReadIniFloat(L"Overlay", L"FlashMaxAlpha", def.flashMaxAlpha, p), 0.0f, 1.0f);
    cfg.flashRangeM             = std::clamp(ReadIniFloat(L"Overlay", L"FlashRangeM", def.flashRangeM, p), 1.0f, 1000.0f);
    cfg.scopeShake              = std::clamp(ReadIniFloat(L"Overlay", L"ScopeShake", def.scopeShake, p), 0.0f, 3.0f);

    // [PauseMenu] begin -- pause_menu.cpp; additive block, owner: pause-menu agent
    cfg.pauseMenuToggle         = ReadIniBool(L"PauseMenu", L"ShowToggle", def.pauseMenuToggle, p);
    cfg.pauseMenuPanel          = ReadIniBool(L"PauseMenu", L"FallbackPanel", def.pauseMenuPanel, p);
    cfg.pauseMenuSfx            = ReadIniBool(L"PauseMenu", L"ToggleSound", def.pauseMenuSfx, p);
    cfg.pauseMenuLabelLang      = std::clamp(ReadIniInt(L"PauseMenu", L"LabelLanguage", def.pauseMenuLabelLang, p), 0, 2);
    cfg.pauseMenuPanelRight     = std::clamp(ReadIniFloat(L"PauseMenu", L"PanelRight", def.pauseMenuPanelRight, p), 0.2f, 1.0f);
    cfg.pauseMenuPanelTop       = std::clamp(ReadIniFloat(L"PauseMenu", L"PanelTop", def.pauseMenuPanelTop, p), 0.0f, 0.9f);
    // [PauseMenu] end

    // [Round 10] Debug / diagnostics
    cfg.actionTrace             = ReadIniBool(L"Debug", L"ActionTrace", def.actionTrace, p);
}

inline void LoadConfig(HMODULE hSelf) {
    auto& cfg = GetConfig();

    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(hSelf, modPath, MAX_PATH);
    std::wstring dir(modPath);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir = dir.substr(0, slash);
    cfg.gameDir = dir;

    // Resolve SFX directory strictly relative to dinput8.dll's own directory:
    //   1. <dllDir>\rpg7_sfx       (primary Phase 2 layout)
    //   2. <dllDir>\rpg7_mod\sfx   (Phase 1 compatibility layout)
    //   3. <dllDir>\sfx            (dev/fallback layout)
    const std::wstring cand1 = dir + L"\\rpg7_sfx";
    const std::wstring cand2 = dir + L"\\rpg7_mod\\sfx";
    const std::wstring cand3 = dir + L"\\sfx";
    if (DirectoryExistsW(cand1)) {
        cfg.sfxDir = cand1;
    } else if (DirectoryExistsW(cand2)) {
        cfg.sfxDir = cand2;
    } else {
        cfg.sfxDir = cand3;
    }

    std::wstring ini = dir + L"\\rpg7_mod.ini";
    if (!FileExistsW(ini)) {
        std::wstring iniAlt = dir + L"\\rpg7_mod\\rpg7_mod.ini";
        if (FileExistsW(iniAlt)) {
            ini = iniAlt;
        }
    }
    cfg.iniPath = ini;
    LoadConfigFromIni(cfg.iniPath, cfg);
}

inline bool ReloadConfig() {
    auto& cfg = GetConfig();
    if (cfg.iniPath.empty()) return false;
    LoadConfigFromIni(cfg.iniPath, cfg);
    return FileExistsW(cfg.iniPath);
}

} // namespace rpg7
