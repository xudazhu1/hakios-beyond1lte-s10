# telephonyd: CoreTelephony's server, saying "no SIM"

`userland/src/telephonyd.m`, launchd job `userland/com.hakios.telephonyd.plist` (`/redwood/bin/telephonyd`, started on
demand). It stands in for Apple's CommCenter, which stays out of the image (`userland/mkjobs.py`'s DENY: it needs an Apple
baseband on PCIe). telephonyd serves CommCenter's two client services and gives every CoreTelephony client the answers of
a device with no SIM and no service.

## Why

With nothing behind those services, every CoreTelephony client's lookup failed (about 190 to 200 failed lookups in a
session). SpringBoard's `SBTelephonyManager` took each failed `CTServerConnection` call as a broken connection
("CTServerConnection returned error: (2, 5). Destroying connection"), built a new one, and asked again. It did this about
once a second while the display was on. Each attempt reset the idle timer (`updateIdleTimerForReason:"IdleTimerReset"`),
so the screen never turned itself off and auto-lock never fired.

## The two services (CoreTelephony, Darwin userland 16.5 / 20F66)

### com.apple.commcenter.xpc: `_CTServerConnection*`

This service uses plain XPC.

- **Request.** A dictionary. `"kRequest"` holds the request's name; there are about 270 names, such as
  `kRegistrationGetProperty`, `kPacketCreateDormancySuspendAssertion`, `kWhois`, `kRegisterNotification` and
  `kSubscriberHomeCountryList`. Each request adds keys of its own; for example, `kRegistrationMCC` names the property
  being asked for.
- **Reply.** Requests that want an answer are sent with `xpc_connection_send_message_with_reply_sync`. CoreTelephony
  treats the answer as an error in only two cases:
  - The answer is not a dictionary. That gives `(2, 5)` (`kCTErrorDomainMach`, `KERN_FAILURE`), the error SpringBoard
    looped on.
  - The answer carries `"kPosixError"` or `"kMachError"`.

  Otherwise CoreTelephony reads the keys it wants, and a missing key means "no value".
- **Requests without a reply.** `kWhois`, `kRegisterNotification` and the assertions are sent without a reply. An
  assertion (dormancy suspend, keep-alive, ...) is a connection of its own and lives as long as it is held.

telephonyd answers every request that wants a reply with an empty dictionary. That gives no country code, no operator, and
"not in emergency callback mode". `serve_ctserver()` is the place for requests that need more. telephonyd never sends
events.

### com.apple.commcenter.coretelephony.xpc: `CoreTelephonyClient`

This service uses NSXPC with the protocol `CTXPCServiceInterface`: 31 incorporated protocols, 384 methods. All methods
but one (`SIMUnlockProcedureDidComplete`) have exactly one reply block. Every reply argument is an object, an integer or a
BOOL.

- **Interface.** telephonyd builds the interface the way `-[CoreTelephonyClientMux _connect_sync]` does: the protocol,
  plus the property-list classes (NSArray, NSDictionary, NSString, NSNumber, NSData) for the 13 carrier-bundle and
  preference arguments and replies.
- **Methods.** telephonyd implements none of them directly. NSXPC forwards each call to `forwardInvocation:`. That method
  reads the reply block's signature from the protocol's extended method types at run time, and always calls the block.
- **Answers that set the "no SIM" state:**

| method | answer |
|---|---|
| `ping:`, `registerForNotifications:completion:` | done (no error) |
| `getSubscriptionInfo:` | `CTXPCServiceSubscriptionInfo` with no subscriptions |
| `getActiveContexts:` | `CTXPCContexts` with no subscriptions |
| `getDescriptorsForDomain:completion:` | `CTServiceDescriptorContainer` with no descriptors |
| `getDualSimCapability:` | `kCTServerConnectionDualSimCapabilityNotSupported` (3) |
| everything else | no value (nil / NO / 0) and `NSError` NSPOSIXErrorDomain `ENODEV` |

With no subscription, a client has no context to ask about. The few requests that still come in (operator name, signal,
last known MCC) are about a SIM or a network, so they get "not on this device". Some requests never reach the server:
CoreTelephonyClient answers them itself because the device says it has no cellular ("Device does not support cellular").

The other services in CommCenter's plist (`cupolicy`, `carrierspace`, `atcs`, the CellularPlan daemon, ...) are looked up
a handful of times per session. telephonyd leaves them alone.

## The seam for the modem

`modem_read()` reads the kernel's `kern.hakios.cellular_up`, `_registered`, `_bars`, `_dbm`, `_radio` and `_operator`
(published by `drivers/modem/hakios.mpss.c` on redwood; the Exynos 9810's Shannon driver, `drivers/modem/hakios.shannon.c`
with `cp=N`, does not publish them yet; see [cellular.md](cellular.md)). `have_subscription()` decides whether there is a SIM to describe. It is
false today, because the kernel publishes registration and signal but no SIM state. When the kernel publishes a SIM, the
work goes in these places:

- `have_subscription()`, to turn it on.
- The `getSubscriptionInfo:` / `getActiveContexts:` answers in `answer_for()`, to describe the subscription.
- `answer_for()` and `serve_ctserver()`, for that subscription's operator, MCC/MNC, registration and signal.

The status bar keeps getting its bars from `inject_sb.c` until then.

## Debugging

`kill -USR1 <telephonyd's pid>` prints every request and method seen so far, with counts and the asking processes, to
the console. The first occurrence of each is printed as it arrives.

## Measured (13 November, build 40, telephonyd loaded as a test job)

**SpringBoard before** (15 s of `oslog`): 15 `IdleTimerReset`, 28 "CTServerConnection returned error (2, 5)", and a new
connection plus dormancy assertion every second.

**SpringBoard started with telephonyd present:**
- No `IdleTimerReset` and no CTServerConnection errors. Over the next 20 s, no new connections or assertions.
- SpringBoard asked `kRegistrationMCC`, `kRegistrationEmergencyCallBackMode`, `kRegistrationBrickMode`,
  `getSubscriptionInfo:`, `getActiveContexts:` and `getUserDefaultVoiceSubscriptionContext:` once each.

A SpringBoard that started before the service existed keeps failing, so the fix shows from the boot on.

**Screen off:**
- A lock-screen wake from the lock button went back off by itself after 6 s ("Animating backlight to state inactive
  ... (idle timer)").
- With Auto-Lock at 1 minute (`maxInactivity` 60), the phone auto-locked.

**Other clients:**
- Clients in that session included SpringBoard, Preferences, bluetoothd, chronod, promotedcontentd, StocksWidget and
  NewsToday2. None crashed.
- chronod asks `kCUPolicyGet` about 7 times a minute.
- Settings > Privacy & Security still shows Location Services ("On").

**telephonyd:** 0.1 s of CPU in 15 minutes.

## gl889: one subscription from the S5000AP SIM state

The S5000AP driver (`drivers/modem/hakios.shannon.c`, `#if CP_S5000AP`) now publishes
`kern.hakios.cellular_sim` (1 when `cp.sim_status` is 0x82 or 0x83) and `kern.hakios.cellular_plmn`
(the serving operator code, e.g. `46011`, only while registered). `modem_read()` reads both;
`have_subscription()` is true when the sysctl is published and `sim != 0`.

With a SIM, `answer_for()` builds the CoreTelephony 16.5 private objects at run time
(`CTXPCServiceSubscriptionContext` slot 1 with a fixed UUID, `CTXPCServiceSubscriptionInfo`,
`CTXPCContexts` with `CTXPCContextInfo`, `CTServiceDescriptor`/`CTServiceDescriptorContainer` for the
requested domain, `CTSignalStrengthInfo`, `CTRegistrationDisplayStatus`, `CTSimLabel`) and answers the
common operator/MCC/MNC/PLMN/registration/RAT/SIM-status string methods and boolean/NSNumber queries.
Selectors change between releases, so every setter is checked with `respondsToSelector:`; returned
objects are held with `CFBridgingRetain` until the reply block returns. Without a SIM (or with a kernel
that does not publish `cellular_sim`) the original no-SIM answers above are unchanged.

The service still sends no notifications unasked: clients that cached no-SIM before the CP reports
SIM ready re-query when Settings is opened; pushing subscription/SIM-state changes to registered
clients is a later step.

### gl890: subscription from boot and temporary answer logs

The CP reports SIM ready only about 42 s after boot, after geod (35 s) and SpringBoard (40 s) have already asked
`getSubscriptionInfo:` / `getActiveContexts:` and cached the empty answer, and Settings still showed no Cellular row.
gl890 therefore makes `have_subscription()` true as soon as the S5000AP driver's `cellular_*` sysctls exist
(`isSimPresent`/`isSimGood` YES, slot 1), so the subscription exists from the first client query. Temporary M1
diagnostics print `telephonyd: answer <selector> -> <object description>` for `getSubscriptionInfo:`,
`getActiveContexts:` and `getDescriptorsForDomain:completion:`, and log the first still-unanswered subscription
selector with its reply types (`subscription query not answered yet`) so missing methods can be added. These logs
are to be removed when M1 is finalized.

### gl891: first-call logs from Preferences/SpringBoard and ctserver

gl890's subscription answers were correct objects (`CTXPCServiceSubscriptionContext` slotID=CTSubscriptionSlotOne with uuid/label/`isSimPresent=YES`),
yet Settings still had no Cellular row. gl891 only adds diagnostics: the first CoreTelephony method call per process from Preferences, SpringBoard and
MobilePhone is logged (`telephonyd: call <selector> <- <proc> ok|FAILED -> <object or number>`), and the first plain-XPC ctserver request from those
processes is logged with its keys (`telephonyd: ctserver <request> <- <proc> keys <keys>`). The answer logic is unchanged from gl890; the logs tell
which ctserver property keys or CoreTelephony methods Settings is missing.

### gl891 second capture and gl892 fixes

gl891-2 (after the carrier restriction cleared) registered the modem normally: LTE 46011 REGISTERED_HOME, 4 bars, RSSI -63 dBm,
`cp: cellular: sim 1 up 1 registered 1 bars 4 dbm -63 radio 8 plmn "46011"`. The capture exposed a SpringBoard crash once the modem
was registered: `inject_sb.c` invoked the serviceStringSetter block with `(data, string)`, but that block takes only the string, so
SpringBoard raised `-[STTelephonyStatusDomainData getCString:maxLength:encoding:]: unrecognized selector` and aborted every launch.
The barsSetter block likewise takes only the bars value. gl892 fixes `update_service_item` to pass `string` only and
`update_signal_item` to pass `shown` only; it also builds `CTMobileEquipmentInfo` / `CTMobileEquipmentInfoList` (slot 1, empty identity
fields) for `copyMobileEquipmentInfo:`, and answers `isPNRSupported:`, `isNetworkReselectionNeeded:`,
`isUnconditionalCallForwardingActive:` and `getStewieSupport:` with a non-failed zero/nil. The operator string in the serial log looks
garbled only because UTF-8 bytes lose the high bit in the 7-bit console capture; the actual NSString is 中国电信.

### gl892 capture and gl893 fixes

gl892 fixed the SpringBoard crash; the modem registered in 1900 ms and the status bar showed four bars. Preferences, however,
never asked CoreTelephony for subscription info: the log showed MobileGestalt answering `cellular-data=false` and
`HasBaseband=false` (no Apple baseband PCI device), and Settings checks `cellular-data` before loading its Cellular pane.
gl893 interposes `MGCopyAnswer`/`MGGetBoolAnswer` in libhakios.sb.dylib (SpringBoard) and libhakios.tweaks.dylib (Preferences)
to answer true for `cellular-data` and `HasBaseband`. It also makes the status-bar timer refresh both the signal and the service
item on every remembered SBStatusBarStateAggregator instance (weak array, up to four), so the operator name and other status
bar hosts update once the modem registers. The non-failed zero/nil answers for `isPNRSupported:`, `isNetworkReselectionNeeded:`,
`isUnconditionalCallForwardingActive:` and `getStewieSupport:` are moved out of the `NSNumber` class branch so BOOL-only
replies no longer report FAILED.

### gl893 capture and gl894 diagnostics

gl893 registered normally, refreshed the status-bar service item and removed all FAILED BOOL replies, but Preferences still
did not query CoreTelephony (it only registered notifications), so Settings still had no Cellular row. gl894 adds logging in the
MobileGestalt interposers (first four calls for cellular-data/HasBaseband in both libhakios.tweaks and libhakios.sb) and a
generic hook in libhakios.tweaks for every class declaring `capabilityBoolAnswer:`; that method returns YES for
cellular-data/HasBaseband/CellularTelephonyCapability and logs the class and hit. This is diagnostic so the next capture
shows whether Preferences evaluates capabilities through MobileGestalt or through PSCapabilityManager/capabilityBoolAnswer.

### gl894 capture and gl895 native MobileGestalt capability

gl894 confirmed that Preferences calls `PSCapabilityManager -capabilityBoolAnswer:` (the hook returned YES for
cellular-data) yet the Cellular row is still absent, and Preferences still only registers for notifications with
telephonyd; the MobileGestalt interposers were never hit. The upstream OnePlus 8 port shows the native row comes
from an IODeviceTree `/baseband` node, and that MobileGestalt caches HasBaseband/cellular-data on the kept
`/private/var` volume (`com.apple.MobileGestalt.plist`). gl895 removes the diagnostic MG/capability hooks, publishes
`/baseband` and `/arm-io/baseband` from XNU's IODeviceTreeSupport (name/device_type baseband, compatible
`baseband,hackios`), and has init remove the kept MobileGestalt cache before Darwin's launchd starts. A
UIStatusBarServer +postStatusBarData:withActions: patch (from the Mi 10 port's umi_cell_settings.m, 0xf28-byte
20F66 layout) fills the signal and service fields so Control Center and the lock screen can show them too.
