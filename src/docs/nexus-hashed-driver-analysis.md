# Analysis: calling the Nexus API of a driver with hashed symbol names (bcm7252s)

How dmxcsa's `NX_HIDDEN` recpump path finds and calls the standard Nexus recpump and
pid channel functions in a driver whose symbol names are hashed (`__xxxxxx`). The driver
itself is used as it is: nothing of it was rebuilt or copied, the analysis only worked out
which hashed name stands for which documented Nexus function. The implementation is
`src/dvb/nexus_find.c`.

- **Reference:** a bcm7252s box with the driver `e4hd` (~8.9 MB) and its loader chain
  `e4hd_1..3`, kernel 4.10.12 armv7l. The Nexus api lives in `e4hd_4.ko`, 13133 function
  symbols, all hashed.
- **Named twin:** the driver `vu_dvb` (`dvb_base.ko`, same chip, plain symbol names). It is
  built from the same Nexus transport code, so every hash→function claim below was checked
  against it.
- **Method:** static disassembly of the module code as it runs in RAM, plus a few read-only
  reads of driver objects (`probe_kernel_read` from a small helper module). No driver
  function was called during the analysis.

---

## 1. Why the functions have to be found by their shape

- The symbol names are hashed, differ from build to build and none of them is exported
  (`e4hd_4` has only 2 `__ksymtab` entries, both unrelated). `__symbol_get()` cannot work.
- The functions are global (`T`) in kallsyms, so their addresses are there; only which one
  is which is unknown. dmxcsa takes the address from the module's own symbol table once the
  function is identified.
- The `.text` of the `.ko` file is encrypted on disk and decrypted at load. Relocations and
  the symbol table stay plain, so calls and sizes can be read from the file, instruction
  values (stored constants) only from the running module. dmxcsa reads the code where it runs.
- The module is held while its functions are used. Where the kernel no longer exports
  `__module_address` (5.15), it is looked up by kallsyms.

---

## 2. Finding the recpump functions

**The cluster.** The recpump implementations lie together in their source order. In the
named driver these are 28 functions with these sizes (bytes):

```
 0 P_GetBufferApi 168        1 P_WriteComplete 180       2 P_Start.part 2520    3 P_Start 80
 4 GetDefaultOpenSettings 92 5 GetDefaultSettings 92     6 Close 68             7 BaseObject_RegUnreg 52
 8 GetSettings 28            9 SetSettings 344          10 Open 2196           11 Start 80
12 StopData 288             13 Stop 80                  14 GetDefaultAddPid 96 15 AddPidChannel 804
16 GetDataBuffer 28         17 GetDataBufferWithWrap 8  18 DataReadComplete 8  19 GetIndexBuffer 60
20 GetIndexBufferWithWrap 68 21 IndexReadComplete 8    22 GetStatus 512       23 GetDefaultTpitFilter 32
24 SetTpitFilter 516        25 RemovePidChannel 364     26 RemoveAllPidChannels 40 27 Obj_P_Finalizer 780
```

A window of 28 consecutive functions of the hashed module is compared against this list:
- positions 17, 18 and 21 must be tiny (≤16 B);
- a function of ≥500 B may differ by at most 45 %;
- any difference above max(40 B, 35 %) adds to the window's cost.

The window with the lowest cost is the cluster; if two windows tie, the search gives up.
On e4hd the cluster has cost 0 (e.g. Open 2196→2284, GetStatus 512→588, AddPid 804→860).

**Checks on the cluster** (all must hold, otherwise the tap is left to the driver):
- 7 calls the named driver makes: AddPidChannel→GetDefaultAddPid, Stop→StopData,
  RemoveAll→RemovePidChannel, RemovePidChannel→SetTpitFilter, Open→GetDefaultSettings,
  Open→SetSettings, Open→Close.
- GetDefaultOpenSettings stores the same defaults: `+0x0c = 12`, `+0x10 = 0x2f000`
  (dataReadyThreshold), `+0x14 = 0x1000`.
- Calls a build may inline (Start→P_Start, GetDataBuffer→P_GetBufferApi,
  DataReadComplete→P_WriteComplete) are not checked; e4hd inlines them.

**Public function of an implementation.** Nexus wraps every implementation in a small
public function that takes the api's lock, calls the implementation and counts the call.
The lock and the count are the two functions that the small callers of the recpump
implementations call most (both from at least ¾ of them; e4hd `__654938`/`__dddda7`, 1631
callers each). The public function is the one small caller of an implementation that calls
both; more than one means no match.

Recpump public functions found on e4hd (they lie contiguously, 0xbe8c1758..0xbe8c1c60):

| dmxcsa | Function | e4hd public | e4hd impl |
|---|---|---|---|
| getdefopen   | NEXUS_Recpump_GetDefaultOpenSettings | `__9e5fa7` | `__04fb8e` |
| open         | NEXUS_Recpump_Open | `__d83951` | `__fc67c2` |
| getsettings  | NEXUS_Recpump_GetSettings | `__8dd3d5` | `__2c930d` |
| setsettings  | NEXUS_Recpump_SetSettings | `__1adbd3` | `__617027` |
| close        | NEXUS_Recpump_Close | `__f784ce` | `__fc35cf` |
| stop         | NEXUS_Recpump_Stop | `__4a45b6` | `__bdb19a` |
| removeall    | NEXUS_Recpump_RemoveAllPidChannels | `__3e50df` | `__318c8e` |
| rmpc         | NEXUS_Recpump_RemovePidChannel | `__4b1b74` | `__286dae` |
| addpc        | NEXUS_Recpump_AddPidChannel | `__f1357d` | `__9d7b27` |
| start        | NEXUS_Recpump_Start | `__b4de91` | `__94a3d5` |
| getbuf       | NEXUS_Recpump_GetDataBuffer | `__d78f52` | `__a168a1` |
| readcomplete | NEXUS_Recpump_DataReadComplete | `__d4e217` | `__f30cea` |

The same search on `hd51_4.ko` (bcm7251s) finds all 12 at cost 0. On `gb_nexus.ko` it finds
no cluster, as expected, and the tap stays with the driver. On `vu_dvb` it finds all 15.

---

## 3. Two pid channel subsystems

The driver has **two** unrelated ways to open a pid channel. Taking the wrong one was the
main trap of the analysis.

### (1) Private transport feed — *not* what dmxcsa uses
- Open `__b61682` → impl `__b0a1fa` → allocator `__10b84a`, module global `0xbf044958`.
- Objects of 2020 B with magic `0x77858805` (written only, never checked).
- The band is **global, not selectable**: `__b0a1fa` always uses
  `*(G + 0x20 + 12*G[0xdc])`, `G = *(0xbf038b10)`.
- Public open takes one params struct (`+12` pid, `+16` pidType), not `(parserBand, pid, settings)`.
- Its Close is `__f1c575`. An early test took it for Open and called it with a band handle,
  which ended in an oops in the teardown. Hence the strict checks in §4.

### (2) Nexus transport — *the one the driver's own recpump tap uses*
- Module global `0xbf03bb10` (the same one `Recpump_Open` checks), objects of 88 B,
  class descriptor `0xbeaddfb4`, no magic.
- `NEXUS_PidChannel_Open(parserBand, pid, settings)` with an explicit band, so each node can
  choose its band.

---

## 4. Finding PidChannel_Open, _Close and _GetDefaultSettings

| e4hd hash | Address | Size | Nexus function | Evidence |
|---|---|---|---|---|
| `__1a336d` | `0xbe8c088c` | 104 B | **`NEXUS_PidChannel_Open(parserBand, pid, settings)`** | `[check 0xbf03bb10, lock __654938, __3ae7be, unlock __dddda7]`; same 104 B as `vu_dvb` `@0x837c8` |
| `__8f28e6` | `0xbe8c08f4` | 72 B | **`NEXUS_PidChannel_Close(handle)`** | `[check 0xbf03bb10, lock, __56677f, unlock]`; same 72 B as `vu_dvb` `@0x83588` |
| `__3ae7be` | `0xbe8b2318` | 136 B | `NEXUS_PidChannel_Open_impl` | `__a0f86a` (band resolve) → `__4fd2c1` (HW open) → `__25a8de` (P_Create) |
| `__56677f` | `0xbe8b23d4` | 84 B | `NEXUS_PidChannel_Close_impl` | loads `0xbeaddfb4`, `__d3ae5d(h, descr, #5)`, clears `obj+84`, tail `__950e60` |
| `__a0f86a` | `0xbe8b3850` | 44 B | `NEXUS_ParserBand_Resolve_priv` | `cmn #1` (−1→NULL); `cmp #23; bls` → index; `cmp #24` → 0; else handle |
| `__4d5c99.part.1` | `0xbe8b3784` | 48 B | ParserBand index→handle | `add r2,r0,#82; ldr r3,[0xbf03bb10, r2,lsl#2]` → table `0xbf03bc58` |
| `__4fd2c1` | — | ~1800 B | `NEXUS_P_HwPidChannel_Open` | middle callee of Open_impl |
| `__25a8de` | `0xbe8b1bb0` | 96 B | `NEXUS_PidChannel_P_Create` | `BKNI_Malloc(88)` → memset → `__58a447(obj, 0xbeaddfb4, ctx)` → parent at `+80`, `+84 = 1` |
| `__58a447` | `0xbe8855d4` | 40 B | `NEXUS_BaseObject_P_Init` | ctx at `+16`, `+20 = 1`, descriptor at `+24` |
| `__d3ae5d` | `0xbe878b88` | — | `NEXUS_PidChannel_BaseObject_P_RegisterUnregister` | — |
| `__950e60` | `0xbe885640` | — | `NEXUS_BaseObject_P_Release` | 148 callers; `vu_dvb` Close_impl tail-calls it |
| `__8476a2` | — | — | `NEXUS_PidChannel_GetDefaultSettings` | impl `__95295d` stores the pid channel defaults |
| `__654938` / `__dddda7` | `0xbe885020` / `0xbe885040` | — | api lock / count | one pair for the whole module |

How `nexus_find.c` picks them:
- **Open:** two functions create a pid channel, one for the playpump and one for Open's
  implementation (≤256 B, exactly 2 callers, sharing a callee with the recpump's Open).
  Open is the public function whose implementation calls the creating function **and** a
  function that resolves a parser band (`cmp rN, #23`, the last band a number can name).
- **Close:** the one other public function near Open (at most 16 functions away) whose
  implementation names the same class constant as the creating function and hands the
  object back as the recpump's Close does. Only `P_Create` and `Close_impl` load the class
  descriptor behind a public `[lock, impl, unlock]` wrapper (in `vu_dvb` the descriptor is
  loaded at four sites, the other two are internal helpers), so this selects exactly Open
  and Close.
- **GetDefaultSettings:** the one function of 16–120 B that stores the pid channel defaults
  `+0x04 = -1, +0x0c = 1, +0x0d = 1, +0x14 = 1`, and its public caller.

Every one must be unique; any ambiguity leaves the tap to the driver.

---

## 5. Object layouts

**`NEXUS_PidChannel`** (88 B, from `__25a8de`):
- `+16` module ctx, `+20` flag = 1, `+24` class descriptor `0xbeaddfb4`
- `+80` parent = the HW pid channel
- `+84` alive flag (1 after create, 0 after Close_impl)

**`NEXUS_P_HwPidChannel`** (the parent):
- `+24` class descriptor `0xbeaddfa8` (the entry before the PidChannel descriptor, as in `vu_dvb`)
- `+76` back link to the owning PidChannel
- `+84` parser band handle

**`NEXUS_ParserBand`:**
- `+24` descriptor `0xbeaddfc0`
- `+76`/`+80` band index
- `+104`/`+108` the same template on every band (also empty ones), **not** an input
  selector; which input feeds a band is decided below the Nexus objects.

---

## 6. demuxN → parser band N

**Rule: `demuxN` taps parser band index `N`, and `DMX_SET_SOURCE` on `demuxN` switches the
input of band `N`, and only that one.**

- **Static:** the band passed to `__1a336d` is not computed from a demux number but taken as
  a stored handle from the per-service context at `CTX+12` (`__5bdf5e`:
  `ldr r3,[CTX,#12]; mov r0,r3; bl __1a336d`).
- **Live object chain** (read-only, one active service on demux0):
  ```
  NEXUS_PidChannel @0xcdd2b580  (+24=0xbeaddfb4, +84=1 alive)
    → +80 parent = HwPidChannel @0xcc13c200  (+24=0xbeaddfa8)
         → +84 = 0xcdd30e00 = parserBand[0]      ⇒ demux0 → index 0
  ```
- **Live switching** with `DMX_SET_SOURCE`:
  - `demux3` → frontend1 (no signal): only band 3 goes silent, bands 0–2 stay live;
  - `demux1` → frontend1: band 1 goes silent;
  - both back to frontend0: bands 0–3 live again.
  An own recpump on index 0–3 delivered clean TS each time, 0 continuity gaps; on index
  5 and 7 nothing.

**Readable chain at runtime:**
`PidChannel+80 → HwPidChannel; HwPidChannel+84 → parserBand; parserBand+76 = index`.
Index → handle: `parserBand[idx] = *(0xbf03bb10 + 4*(idx+82))` (table `0xbf03bc58`, index
0..23, as `__a0f86a`/`__4d5c99` resolve it).

The feed subsystem's table `G+0x20` (12-byte entries, `G[0xdc]` = current index) is a
different layer: its band 0 (`0xcdd2b280`) is not in the Nexus table, but it is the same
index 0.

---

## 7. What `NX_HIDDEN` does

The same as the driver's own recpump tap:
`NEXUS_Recpump_Open(default settings)`, per PID
`NEXUS_PidChannel_Open(parserBand[demuxN], pid, settings)` + `AddPidChannel`, and on the way
back `NEXUS_PidChannel_Close(handle)`. The band of a node is `parserBand[demuxN]`.

`lsmod` shows only `e4hd`, `e4hd_1..3` and `dmxcsa`, so the demux glue and the
`DMX_SET_SOURCE` handler live inside `e4hd` itself.

Result on the reference box: all 15 functions found; the tap hands over evenly with at most
11 KB waiting instead of blocks of 188 KB up to 331 ms apart, so the pace is off. 24 channel
changes between encrypted and free channels: 0 overflows, 0 continuity gaps, 0 packets
without key.
