# Xbox Device Portal — wedged AppX deployment: workaround research

Date: 2026-11-21 ~16:00 EST. Author: wdp-wedge research agent (read-only; GETs only, no deploy/launch/stop/kill/uninstall/reboot, console lock untouched).
Context: Tiramisu 0.2.2.156 upload 15:21 EST, state 204 installRunning, packages stuck on .155, new uploads 409. Same wedge hit .154 earlier (14:02-15:00, cleared only by Ben's reboot). Ben refuses a second reboot and wants a workaround.

## 0. HEADLINE — the wedge cleared ON ITS OWN, no reboot

At ~15:58 EST (between the 15:53 wedge confirmation and my 15:58 probe), the .156 install COMPLETED BY ITSELF:

- State endpoint: HTTP 200, body `{"Code":0,"CodeText":"The operation completed successfully.","Reason":"Success","Success":true}`
- Packages endpoint: lists `Xan.Tiramisu_0.2.2.156_x64__x81jywntpvgne`; .155 is GONE.
- Process list: tiramisu.exe PID 5040, IsRunning true, PFN .156, Version 0.2.2.156, WorkingSet 183 MB (+ RuntimeBroker PID 5808 for the same package).
- App server :9127 is UP (`running:true`, last launch Sekiro / started — the lane coordinator is already on the .156 launch test).

So the .156 install took ~32-37 min wall-clock (upload 15:21 -> done ~15:53-15:58) instead of the normal ~5 s. The deployment was not deadlocked — it was extremely slow, or a ~30-40 min phase timeout fired. Trigger unknown from outside.

CAVEAT: this is 1-for-2. The .154 wedge did NOT self-clear in 50+ min of observation (probes 14:14/14:26/14:36/14:52 all 409, packages .153) and needed the reboot. Waiting is the best first move (free, zero risk, worked this time) but is NOT guaranteed.

## 1. Endpoint inventory (portal JS audit + MS Learn Xbox reference)

Audited ALL FIVE portal JS files in /tmp/portal-ui/ (common.js, common-xbox.js, controls.js, rest.js, workspace-definitions.js; fetched 14:36 today) plus the MS Learn Xbox Device Portal REST API reference. The previous agent audited rest.js only — the route set below is the complete UI surface.

### Package manager (the deployment surface)
| Route | Method (per JS) | Notes |
|---|---|---|
| /api/app/packagemanager/package?package=<name> | POST | Install. ONLY param is `package` (filename). NO force-shutdown / option params exist. Multipart body (appx + cert + deps). |
| /api/app/packagemanager/package?package=<name> | DELETE | Uninstall. FORBIDDEN by standing rule (game files/saves in LocalState). |
| /api/app/packagemanager/packages | GET | Installed apps. NO-AUTH on this build. Params: streamable, includeframeworkpackages. VERIFIED working. |
| /api/app/packagemanager/state | GET | Install status. 200 = last result (JSON Code), 204 = installRunning, 404 = no action. NO-AUTH. VERIFIED (200/Code 0 after clear). |
| /api/app/packagemanager/certificate?package=<name> | POST | Install signing cert. |
| /api/app/packagemanager/register?folder=<b64> | POST | Register a loose-folder app. Alternate deploy path — see §4.5. |
| /api/app/packagemanager/upload?destinationFolder=<b64> | POST | Upload an entire folder to the console (multipart). Alternate deploy path — see §4.5. |
| /api/app/packagemanager/pullinstall | POST | JSON body; console pulls package from a URL/share. Same deployment service underneath. |
| /api/app/packagemanager/contentgroups? | GET/POST | Optional-package content groups. Not relevant to the wedge. |
| /api/app/packagemanager/networkapp | ? | Referenced in JS; purpose unclear, not pursued. |

### Task manager / processes — CORRECTIONS to the prior audit
| Route | Method (per JS) | Notes |
|---|---|---|
| /api/taskmanager/app?package=<b64>&forcestop= | POST / DELETE | POST starts app; DELETE stops it (forcestop=yes forces). DELETE without forcestop = graceful stop. |
| /api/taskmanager/app/state?package=<b64>&state=suspend\|resume | PUT (t-helper) | SUSPEND or RESUME an app. NOT a state query (prior "no app-state query" claim was imprecise — the endpoint exists but it acts, it does not report). |
| /api/taskmanager/process?pid=<n>&containerId= | DELETE | Kill ONE process by PID. A force-kill — conflicts with the standing no-force-kill rule; see §4.6. |
| /api/resourcemanager/processes[?containerId=] | GET (+ WebSocket) | **PROCESS LIST — WORKS on this build (HTTP 200, verified live).** The prior claim "no process list" was WRONG: it tested /api/taskmanager/list (404) and /api/taskmanager/processes (501) but missed the resourcemanager endpoint. Returns AppName, ImageName, ProcessId, PackageFullName, CPU, memory, IsRunning. This is the key diagnostic for any future wedge. |
| /api/resourcemanager/systemperf | GET | VERIFIED working (CPU/mem/GPU/network snapshot). |
| /api/taskmanager/list, /api/taskmanager/processes | — | 404 / 501 on this build (prior agent, confirmed pattern). Do not use. |

### Filesystem (app data — read path works without the app server)
| Route | Method | Notes |
|---|---|---|
| /api/filesystem/apps/knownfolders | GET | VERIFIED: returns ["DevelopmentFiles","LocalAppData"]. |
| /api/filesystem/apps/file?knownfolderid=&packagefullname=&path=&filename= | GET / POST / DELETE | Read/upload/delete files in an app's data folder (e.g. tiramisu.log from LocalState). GET is a read-only log path when :9127 is dark. POST is an upload (state-changing). |
| /api/filesystem/apps/files? / folder? / rename? | GET / POST | List/create/rename. Same family. |

### Other routes present in the JS (verified status where probed)
- /api/os/info, /api/os/devicefamily, /api/os/machinename — GET, no-auth, work.
- /api/power/state, /api/power/battery, /api/power/cfg/, /api/power/activecfg?, /api/power/sleepstudy/* — GET; state is no-auth.
- /api/control/restart, /api/control/shutdown — POST. FORBIDDEN (reboot/shutdown).
- /api/users/activeuser — GET; 500s on this console (known, not a signal).
- /api/windowmanager/windows — GET; FAILS on this build (verified: Code -2147023143 "no more endpoints available from the endpoint mapper", user service unreachable). Not usable.
- /api/wer/reports, /api/wer/report/files?, /api/wer/report/file? — GET; VERIFIED working, all report lists EMPTY (no crash reports — the .155 guest exception left no WER trace).
- /api/debug/dump/usermode/*, /api/debug/dump/kernel/* — crash-dump control/list. Not probed; diagnostic only.
- /api/etw/providers, /api/etw/customproviders, /api/etw/session/realtime — ETW tracing. Not probed.
- /api/wpr/status, /api/wpr/trace*, /api/wpr/boottrace* — Windows Performance Recorder. Not probed.
- /api/featuremanager/features, /api/featuremanager/features/state? — optional features. Not probed.
- /api/registryeditor/rootkeys, /api/registryeditor/subkeys?, /api/registryeditor/values? — registry read. Not probed; unlikely to help (deployment state is not registry-driven).
- /api/devicemanager/devices, /api/containermanager/containers, /api/networking/ipconfig, /api/wifi/*, /api/bt/* — device/network admin. Not relevant.
- /ext/xbox/info, /ext/status, /ext/fiddler, /ext/settings/alwayson — present in JS. /ext/screenshot works (used constantly) though its string is built dynamically, not a literal in the JS.
- /ext/app/deployinfo — POST with JSON body [{PackageFullName, OverlayFolder?}], returns DeployType/DeployPath/DeploySize (MS Learn Xbox reference). GET returns 404 (verified); POST untested (outside this agent's GET-only brief). Diagnostic only, not a fix.
- /ext/remoteinput, /ext/remoteinput/controllers, /ext/smb/developerfolder, /ext/user, /ext/networkcredential, /ext/httpmonitor/sessions, /ext/settings, /ext/xboxlive/sandbox, /ext/app/sshpins — documented in the MS Learn Xbox reference; not in the saved JS as literals (dynamically constructed or other pages). None offers a deployment control.

## 2. "No cancel endpoint" — CONFIRMED, thoroughly

- Zero occurrences of "cancel" or "abort" (any case, any suffix) in ANY of the five JS files.
- No cancel route in the MS Learn core API reference or the Xbox API reference. The documented deployment surface is install / state / packages / uninstall / register / upload / pullinstall only.
- The state endpoint is read-only (GET); nothing in the UI or docs can terminate an in-flight deployment.
- WinAppDeployCmd.exe uses the same WDP REST APIs underneath — no additional capability, would hit the same 409.
- CONCLUSION: there is no supported way to cancel a stuck WDP deployment. Any unstick must come from (a) the deployment finishing on its own, (b) removing whatever it is waiting on, or (c) bypassing the install pipeline (loose-folder path).

## 3. Evaluations

### (a) "Install completed, only state reporting stuck?"
RULED OUT for the wedge phase, CONFIRMED as the eventual outcome. During the wedge, packages listed ONLY the old version (.155 at 15:29/15:34/15:44/15:51) — the new package genuinely was not installed yet, so the state endpoint was telling the truth. Verification without a deploy is straightforward and was used here: GET /api/app/packagemanager/packages (no-auth) is the ground truth for installed version; GET /api/app/packagemanager/state returns 200 + Code 0 when the deployment actually completes. Launching the app to check its version is unnecessary — and launching during a wedge is a state-changing act the lane coordinator owns, not a diagnostic. (Post-clear, the process list confirmed Version 0.2.2.156 independently.)

### (b) "Lock is session-scoped (fresh login + re-upload)?"
RULED OUT. The state endpoint returns 204 installRunning with NO authentication at all, and the 409 "Another deployment is running" is returned to any caller. The lock lives in the console's deployment service, not in any portal session. A fresh login changes nothing (the .154 retry and the .156 deploy both ran under fresh jars and still hit the same lock).

### (c) "App running/idle at deploy time correlates with the wedge?"
REFUTED as stated; a REFINED version fits all six deploys. Lane-note evidence (app state at each deploy):
- .151 DEPLOYED FINE — app up on .150, idle (relaunched after the .150 first-launch kill).
- .152 DEPLOYED FINE — app up on .151, idle (relaunched after the .151 hang-kill).
- .153 DEPLOYED FINE — app up on .152, idle (relaunched after the .152 hang-kill).
- .154 WEDGED — app up on .153, idle, after the .153 launch test (loader past DllMain, guest failed at IMPORT; partial guest image mapped).
- .155 DEPLOYED FINE (~5 s) — app up on .154, idle, freshly launched 15:09 post-reboot; the .154 launch test was SKIPPED, so the process had never run a guest.
- .156 WEDGED — app up on .155, idle, after the .155 launch test (guest RAN, died on unhandled C++ exception 0xe06d7363).
The app was up/idle at ALL six deploys, so "running/idle" does not separate the outcomes. What DOES separate them perfectly (6/6): the wedge hit exactly the two deploys where the app process had RUN (or attempted) A GUEST LOAD in its current lifetime, and never hit the four deploys onto a FRESH process that had never run a guest.

### Leading mechanism theory (UNPROVEN, best fit for the evidence)
MSIX servicing refuses to touch a package while in use (ERROR_PACKAGES_IN_USE 0x80073D02 is the normal failure mode; the WDP path instead appears to WAIT). The leading theory: the deployment service must terminate/quiesce the old app process before replacing it (the "UninstallingPreviousVersion" phase), and a post-guest Tiramisu process does not terminate promptly — a guest thread (or loader state) keeps it alive or blocks its shutdown path (after the .155 unhandled exception, the guest thread may sit suspended at the exception site; after the .153 IMPORT failure, the loader's partial map may hold state). The deployment then waits indefinitely with no timeout on that wait. Fresh processes terminate promptly, so those deploys finish in ~5 s. The .156 self-clear at ~35 min is consistent with the stuck process finally exiting (OS lifecycle reclamation of the idle app, or the hung thread unwinding) and the install then completing in seconds. The .154 non-clear in 50+ min shows the wait is not reliably bounded. This theory is TESTABLE (see prevention in §5): deploy only onto a fresh process and the wedge should stop occurring.

### (d) Other non-reboot, non-uninstall, non-force-kill paths
See the ranked list in §4. The viable ones are: waiting (proven this time), prevention (fresh process before deploy), graceful stop, suspend/resume, and the loose-folder bypass. The per-PID kill exists as an endpoint but conflicts with the standing no-force-kill rule.

## 4. Candidate workarounds, ranked (for the NEXT wedge — .156 is already installed)

### 1. WAIT ~40 minutes — VERIFIED WORKING (this time). Likelihood: moderate. Risk: none.
- Steps: keep polling state + packages every ~5 min. Do nothing else.
- Evidence: .156 self-cleared at ~32-37 min with Code 0, no reboot, no intervention.
- Caveat: .154 did NOT self-clear in 50+ min. Waiting is 1-for-2. Still the correct first move every time: it costs nothing and cannot make anything worse. If nothing moves by ~45 min, escalate to the options below.
- No documented server-side timeout was found in MS docs or web search; the ~35 min figure is observed behavior only (n=1 success).

### 2. PREVENTION — deploy only onto a FRESH app process. Likelihood of preventing recurrence: good (theory fits 6/6). Risk: none.
- Steps (lane coordinator, before EVERY future deploy): after any guest launch test, POST /api/stop to the app (guest shutdown), then relaunch the app via the portal so the deploy meets a process that has never run a guest. Or simply relaunch the app fresh before deploying.
- This is the single highest-value change: it attacks the leading mechanism (post-guest process blocking the uninstall phase) and costs ~30 s per deploy. Test on .157: if deploys onto fresh processes keep succeeding and the wedge never recurs, the theory is confirmed in practice.

### 3. GRACEFUL STOP of the app, then wait / re-deploy — UNTESTED. Likelihood: moderate. Risk: low.
- Steps: DELETE /api/taskmanager/app?package=<b64 PFN> WITHOUT forcestop (graceful stop — this is NOT a force-kill and does not violate the standing rule). Then watch state/packages: if the deployment was waiting on the app process, the install may complete within seconds-to-minutes; if the state goes to a terminal failure, re-deploy normally.
- Why it might work: if the wedge is the deployment waiting for the app process to exit, asking the process to exit gracefully removes the blocker.
- Why it might not: if the process is wedged (a thread stuck in guest code), a graceful stop may hang the same way the deployment's own terminate request did.
- Note: do NOT use forcestop=yes — that is the forbidden force-kill. Do NOT stop the app while a guest is mid-launch; /api/stop the guest first if the app server is reachable (during a wedge it is dark, so this is moot — the guest is already dead or never started).

### 4. SUSPEND then RESUME the app — UNTESTED, speculative. Likelihood: low. Risk: low.
- Steps: PUT /api/taskmanager/app/state?package=<b64>&state=suspend, wait ~60 s, then state=resume.
- Why it might work: suspend forces the process into a quiesced lifecycle state; if the deployment is waiting on quiescence rather than exit, this could satisfy it. Resuming afterwards restores normal operation.
- Why it probably will not: suspend FREEZES the process in place — it does not release file locks or exit, and the deployment most likely needs exit, not quiescence. Listed because it is the only other non-destructive lifecycle lever the portal exposes. Cheap to try (one PUT each way), harmless if it does nothing.

### 5. LOOSE-FOLDER bypass (upload + register) — UNTESTED. Likelihood: low-moderate. Risk: low-medium.
- Steps: (1) Extract the .156/.157 msix on mineplex (msix is a zip; keep AppxManifest.xml + files). (2) POST the folder via /api/app/packagemanager/upload?destinationFolder=<b64> (multipart, same pattern as the install POST). The upload itself is inert — it only stages files. (3) POST /api/app/packagemanager/register?folder=<b64 path> to register the loose folder as the app.
- Why it might work: register goes through RegisterPackageAsync, a different entry point than the install POST's AddPackageAsync, and the WDP 409 guard may only wrap the install path. It bypasses the stuck MSIX install pipeline entirely.
- Why it might not: the deployment service may serialize ALL operations for the same package family (then register 409s/fails the same way); registering an already-registered family may fail with ERROR_PACKAGE_ALREADY_EXISTS (the old .155/.156 staged package would need removal first — FORBIDDEN); the loose-folder app's install location differs (LocalState is keyed by package family, so game files/saves SHOULD carry over, but that is untested for this app).
- Test cheaply and safely: step (2) alone proves the upload path works; step (3) is the real test and its failure mode is informative (409 = same lock; already-exists = needs removal; success = wedge bypassed). Only attempt after waiting + graceful stop have failed.

### 6. PER-PID KILL of the hung process — EXISTS as an endpoint, but CONFLICTS WITH THE STANDING RULE. Likelihood if used: moderate-high. Risk: medium.
- Endpoint: DELETE /api/taskmanager/process?pid=<n> (verified present in rest.js; takes pid + optional containerId).
- Steps: GET /api/resourcemanager/processes, find the Tiramisu PID (and confirm it is the STALE pre-deploy process, e.g. PFN shows the OLD version), DELETE that PID only, then watch state/packages.
- Why it would work: if the deployment is waiting on that one process to exit, killing it removes the blocker directly — the most surgical unstick available.
- Why it is last: the standing rule forbids force-killing the Tiramisu app. A per-PID kill IS a force-kill of the app process. It must NOT be used without Ben explicitly authorizing an exception for a specific wedge. Secondary risks: killing the wrong PID (mitigated by matching ImageName + PFN first); killing a process mid-write could corrupt in-flight state (the app server is dark during a wedge and no guest is running, so practical risk is low — LocalState game files are not touched by a process kill).
- This is the option to put to Ben if waiting + graceful stop + loose-folder all fail and he still refuses a reboot: "kill just the hung app process (not the console, not the app install) vs keep waiting."

### 7. Diagnostic-only: POST /ext/app/deployinfo — NOT a fix.
- POST a JSON array [{PackageFullName}] to /ext/app/deployinfo; returns DeployType / DeployPath / DeploySize. May reveal the install's phase or path. GET 404s (verified); POST untested (outside this agent's GET-only brief). Use it to LEARN about a future wedge, not to clear one.

## 5. Ruled out (with reasons)
- Cancel-deployment endpoint: does not exist (JS + docs audit, §2).
- Fresh login + re-upload: lock is server-side, visible with no auth at all (§3b).
- Re-upload during a wedge: 409 every time (verified 4x across both wedges).
- WinAppDeployCmd: same REST APIs, no new capability.
- /api/taskmanager/list, /api/taskmanager/processes: 404/501 on this build. (But /api/resourcemanager/processes DOES work — use that.)
- /api/windowmanager/windows: fails on this build (RPC endpoint-mapper error, verified).
- /api/taskmanager/app/state as a QUERY: it is suspend/resume, not a query.
- Reading deployment logs / Event Viewer: no remote path exists on this console (no PowerShell remoting, no SSH into the console OS; WER reports are empty).
- Uninstall + reinstall: FORBIDDEN by the standing rule (and unnecessary — the update path preserves LocalState).
- Reboot: PROVEN to work (.154) but refused by Ben. Last resort only, his hands only.

## 6. Playbook for the next wedge (in order)
1. Confirm wedge: state 204 + packages old version + upload 409 (3 checks, ~2 min).
2. WAIT 40 min, polling every ~5 min. (.156 cleared at ~35 min.)
3. During the wait, GET /api/resourcemanager/processes: note whether a Tiramisu process with the OLD PFN is still alive — that is the prime suspect and the evidence for step 4/5.
4. Graceful stop: DELETE /api/taskmanager/app WITHOUT forcestop. Wait 10 min, polling.
5. Suspend/resume cycle (one PUT each way). Wait 10 min.
6. Loose-folder bypass: upload the extracted package, attempt register, read the error.
7. Per-PID kill ONLY with Ben's explicit authorization for that wedge.
8. Reboot ONLY with Ben's explicit authorization.
And ALWAYS, before every future deploy: relaunch the app fresh (or /api/stop the guest + relaunch) so the deploy never meets a post-guest process (§4.2).

## 7. Corrections to prior findings (for the lane record)
- "No process list on this Xbox portal build" is WRONG: /api/resourcemanager/processes (GET) works and returns full process details including PFN + version. The prior agent tested the wrong endpoints.
- "No app-state query" is imprecise: /api/taskmanager/app/state exists but it SUSPENDS/RESUMES; it does not report state.
- The prior JS audit covered rest.js only; the full five-file audit adds no new deployment routes but confirms the route set and the install POST's parameter poverty (package name only, no force options).
- The .156 wedge self-clearing at ~35 min is new evidence: a wedge is not necessarily permanent, and the 30-min BLOCKED-escalation threshold should probably move to ~45 min (waiting is free; the reboot decision can wait until the self-clear window has passed).

## Addendum 2026-11-22 (.215 wedge) -- deploy-a-new-version is NOT reliable
- The .215 deploy did NOT clear the 0x8004090A launch wedge (unlike .200 clearing .199). The .214 entry was NOT cleared by the .215 install (both .214 + .215 still listed). Launch failed 4x (immediate, +10min, +40min, +60min) with HTTP 400 0x8004090A, :9127 DOWN, wedge persisting 45-50+ min.
- Do NOT rely on a new-version deploy to clear a launch wedge. The reliable clearing steps remain: wait for self-clear (precedent .156 ~35 min, .199 ~4.5h) and retry the launch periodically; graceful stop cleared a deploy wedge once (.212) but does not apply here (app already down, nothing to stop).
- Retry the launch with SHORT execs only (a long sleep-wait exec lost its result on a Skye drop at 819s).

## Addendum 2026-11-22 (.215 wedge) -- deploy-a-new-version is NOT reliable
- The .215 deploy did NOT clear the 0x8004090A launch wedge (unlike .200 clearing .199). The .214 entry was NOT cleared by the .215 install (both .214 + .215 still listed). Launch failed 4x (immediate, +10min, +40min, +60min) with HTTP 400 0x8004090A, :9127 DOWN, wedge persisting 45-50+ min.
- Do NOT rely on a new-version deploy to clear a launch wedge. The reliable clearing steps remain: wait for self-clear (precedent .156 ~35 min, .199 ~4.5h) and retry the launch periodically; graceful stop cleared a deploy wedge once (.212) but does not apply here (app already down, nothing to stop).
- Retry the launch with SHORT execs only (a long sleep-wait exec lost its result on a Skye drop at 819s).
