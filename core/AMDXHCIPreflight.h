//
//  AMDXHCIPreflight.h
//  Deterministic xHCI hand-off for AMD platforms (hackintosh).
//
//  Header-only, IOKit-free, allocation-free, no libc. Includes into exactly one
//  translation unit (a kext source file). Every register access goes through the
//  amdxhci::Io callback table, so the exact same code can be unit tested on the
//  host against a simulated controller (see test_amdxhci.cpp).
//
//  Two profiles share one code path:
//
//  minimal (MinimalDefaults, what the kext runs by default since v2):
//    1. sanity: is there a real controller behind BAR0 (or a phantom device)?
//    2. xHCI legacy support: mask the BIOS SMI enables, take OS ownership
//    3. drain CNR, then halt the controller (clear RS / INTE)
//    4. clear stale PORTSC.WRC (warm-reset change) without touching the rest
//
//    This is what Linux does on an AMD xHC before the driver binds
//    (pci-quirks.c, quirk_usb_handoff_xhci), plus the one PORTSC fix the
//    GUX fork has. Nothing else has to be repaired on Renoir: see
//    MinimalDefaults below for the evidence.
//
//  full (Defaults, v1 behaviour, opt-in with -amdxhci_full):
//    5. host controller reset (HCRST), bounded, single attempt
//    6. zero CRCR / DCBAAP / CONFIG (no firmware DMA state left)
//    7. write-1-to-clear USBSTS and every port change bit, unstick link states
//    8. disable MSI and MSI-X enable bits at the PCI level
//    9. optional PCIe function level reset ahead of everything else
//
//  Every wait is bounded by its own timeout (there is no global ceiling);
//  the code is idempotent and safe to run on a controller that is already
//  in a clean state.
//

#ifndef AMDXHCI_PREFLIGHT_H
#define AMDXHCI_PREFLIGHT_H

/* Bumped whenever the default profile changes; the kext logs it. */
#define AMDXHCI_PF_VERSION "3.1.1"

#include <stdint.h>

namespace amdxhci
{

/* ------------------------------------------------------------------------- */
/* Register map (xHCI 1.0 / 1.1, offsets into BAR0)                          */
/* ------------------------------------------------------------------------- */
enum
{
	kRegCapBase	= 0x00,
	kRegHciVersion	= 0x02,
	kRegHcsParams1	= 0x04,
	kRegHccParams	= 0x10,

	kOpUsbCmd	= 0x00,
	kOpUsbSts	= 0x04,
	kOpCrcrLo	= 0x18,
	kOpCrcrHi	= 0x1C,
	kOpDcbaapLo	= 0x30,
	kOpDcbaapHi	= 0x34,
	kOpConfig	= 0x38,
	kOpPortBase	= 0x400,
	kOpPortStride	= 0x10,

	kCapLengthMin	= 0x20,
	kCapLengthMax	= 0xFC,
	kHciVersionMin	= 0x0090,
	kHciVersionMax	= 0x0140,
	kMaxPorts	= 127,
	kMaxSlots	= 255,

	kPciCommand	= 0x04,
	kPciStatus	= 0x06,
	kPciCapPtr	= 0x34,
	kPciCapMsi	= 0x05,
	kPciCapMsix	= 0x11,
	kPciCapPm	= 0x01,
	kPciCapPcie	= 0x10
};

/* USBCMD / USBSTS bits */
enum
{
	kCmdRunStop	= 0x00000001u,
	kCmdReset	= 0x00000002u,
	kCmdIntEn	= 0x00000004u,
	kCmdHsErrEn	= 0x00000008u,
	kCmdWrapEvent	= 0x00000400u,
	kStsHalted	= 0x00000001u,
	kStsHsErr	= 0x00000004u,
	kStsEventInt	= 0x00000008u,
	kStsPortChange	= 0x00000010u,
	kStsSaveRestErr	= 0x00000400u,
	kStsNotReady	= 0x00000800u,
	kStsHcError	= 0x00001000u
};

/* PortSC bits */
enum
{
	kPortConnStat	= 0x00000001u,
	kPortEnabled	= 0x00000002u,
	kPortOverCurr	= 0x00000008u,
	kPortReset	= 0x00000010u,
	kPortPower	= 0x00000200u,
	kPortLinkWrStrobe = 0x00010000u,
	kPortConnChange	= 0x00020000u,
	kPortEnChange	= 0x00040000u,
	kPortWarmRstChg	= 0x00080000u,
	kPortOverCurrChg = 0x00100000u,
	kPortResetChg	= 0x00200000u,
	kPortLinkStChg	= 0x00400000u,
	kPortCfgErrChg	= 0x00800000u,
	kPortWakeEn	= 0x02000000u,
	kPortDisconnWakeEn = 0x04000000u,
	kPortOverCurrWakeEn = 0x08000000u,
	kPortWarmReset	= 0x80000000u,

	kPortChangeBits	= 0x00FE0000u,
	kPortWriteBack	= (kPortPower | 0x0000C000u | kPortWakeEn | kPortDisconnWakeEn |
			   kPortOverCurrWakeEn)
};

/* Port link states (PLS) */
enum
{
	kLinkU0		= 0,
	kLinkU3		= 3,
	kLinkDisabled	= 4,
	kLinkRxDetect	= 5,
	kLinkInactive	= 6,
	kLinkPolling	= 7,
	kLinkRecovery	= 8,
	kLinkHotReset	= 9,
	kLinkCompliance	= 10,
	kLinkLoopback	= 11,
	kLinkResume	= 15
};

/* Legacy support capability */
enum
{
	kExtCapLegacySup	= 1,
	kExtCapMaxWalk		= 64,
	kLegSupBiosOwned	= 0x00010000u,
	kLegSupOsOwned		= 0x01000000u,
	/*
	 * USBLEGCTLSTS write recipe, the same one Linux uses in
	 * pci-quirks.c: keep the read-only fields (bits 1..3, 5..12, 17..19)
	 * exactly as the firmware left them, drop everything else -- bit 0 is
	 * the top level SMI enable, so writing it as 0 silences the SMI -- and
	 * write 1 to the three write-to-clear status bits at 29..31.
	 */
	kLegCtlPreserve		= 0x000E1FEEu,
	kLegCtlSmiEvents	= 0xE0000000u
};

/* ------------------------------------------------------------------------- */
/* Result flags                                                              */
/* ------------------------------------------------------------------------- */
enum
{
	kFlagPhantom		= 1u << 0,	/* no usable controller behind BAR0 */
	kFlagBailSafe		= 1u << 1,	/* nothing at all was written */
	kFlagRegFault		= 1u << 2,	/* a MMIO read returned ~0 mid-flight */
	kFlagCnrTimeout		= 1u << 3,
	kFlagLegacyMissing	= 1u << 4,
	kFlagHandoffForced	= 1u << 5,	/* BIOS semaphore had to be cleared by force */
	kFlagHandoffTimeout	= 1u << 6,
	kFlagHalted		= 1u << 7,
	kFlagResetOk		= 1u << 8,
	kFlagResetTimeout	= 1u << 9,
	kFlagRingsZeroed	= 1u << 10,
	kFlagPortsCleared	= 1u << 11,
	kFlagRxDetectForced	= 1u << 12,
	kFlagMsiOff		= 1u << 13,
	kFlagSkew		= 1u << 14,	/* port loop hit a register fault */
	kFlagDryRun		= 1u << 15,	/* classify only: zero writes by design */
	kFlagFlrOk		= 1u << 16,	/* PCIe function level reset completed */
	kFlagFlrSkipped		= 1u << 17,	/* no PCIe capability, or no FLR support */
	kFlagFlrTimeout		= 1u << 18,	/* FLR never reported completion */
	kFlagMinimal		= 1u << 19,	/* legacy-handoff-only profile */
	kFlagWrcFixed		= 1u << 20,	/* stale PORTSC.WRC written back */
	kFlagHaltTimeout	= 1u << 21,	/* HCH not observed before the poll budget */
	kFlagUnsafeState	= 1u << 22	/* live readiness/stop/reset prerequisites failed */
};

enum
{
	kStatusOk	= 0,
	kStatusWarn	= 1,
	kStatusBailed	= 2
};

/* ------------------------------------------------------------------------- */
/* I/O back end                                                              */
/* ------------------------------------------------------------------------- */
struct Io
{
	void*		ctx;
	/* MMIO: offset is relative to BAR0, *fault is set when the read is bogus */
	uint32_t	(*read32)(void* ctx, uint32_t off, bool* fault);
	void		(*write32)(void* ctx, uint32_t off, uint32_t val);
	uint8_t		(*read8)(void* ctx, uint32_t off, bool* fault);
	/* PCI config space */
	uint8_t		(*cfg_read8)(void* ctx, uint8_t off);
	uint16_t	(*cfg_read16)(void* ctx, uint8_t off);
	void		(*cfg_write16)(void* ctx, uint8_t off, uint16_t val);
	/* timing / logging */
	void		(*sleep_ms)(void* ctx, uint32_t ms);
	uint32_t	(*spent_ms)(void* ctx);
	void		(*log)(void* ctx, const char* msg);

	uint32_t	bar_size;
	uint16_t	vendor;
	uint16_t	device;
};

struct Options
{
	bool		halt;			/* clear USBCMD.RS and wait for HCH */
	bool		handoff;		/* touch the legacy support capability */
	bool		reset;			/* halt + host controller reset */
	bool		ports;			/* clear port change bits / unstick PLS */
	bool		msi;			/* disable MSI and MSI-X enables */
	bool		portsc_wrc;		/* clear stale PORTSC.WRC, preserve the rest */
	bool		rxdetect_all;		/* force RxDetect on every port, not only stuck ones */
	bool		dryrun;			/* classify only: no MMIO write, no PCI-config write */
	bool		flr;			/* PCIe function level reset before anything else */
	bool		no_force_handoff;	/* on BIOS_OWNED timeout, do NOT clear the semaphore by force */
	uint32_t	cnr_ms;			/* wait for CNR to drain */
	uint32_t	halt_ms;		/* wait for HCH after clearing RS */
	uint32_t	reset_ms;		/* wait for HCRST to self-clear */
	uint32_t	handoff_ms;		/* wait for BIOS_OWNED to clear */
	uint32_t	reset_retries;		/* legacy option retained; unknown reset state is never retried */
	uint32_t	flr_ms;			/* wait for FLR to report completion */
	uint32_t	d0_ms;			/* PCI D3->D0 settle, used by the kext side */
	uint32_t	max_total_ms;		/* recorded, not enforced by the current code */
	int		log_level;		/* 0 silent, >=1 one report line */
};

struct Report
{
	int		status;
	uint32_t	flags;
	uint8_t		mode;			/* 1 = minimal profile (handoff only) */
	uint16_t	vendor;
	uint16_t	device;
	uint32_t	bar_size;
	uint16_t	hci_version;
	uint8_t		cap_length;
	uint8_t		num_ports;
	uint8_t		num_slots;
	uint16_t	num_intrs;
	uint32_t	legs_off;		/* 0xFFFFFFFF when absent */
	uint32_t	cmd_before;
	uint32_t	sts_before;
	uint32_t	cmd_after;
	uint32_t	sts_after;
	uint32_t	wait_cnr_ms;
	uint32_t	wait_halt_ms;
	uint32_t	wait_reset_ms;
	uint32_t	wait_handoff_ms;
	uint32_t	wait_flr_ms;
	uint32_t	total_ms;
	uint32_t	rxdetect_mask_lo;	/* ports 0..31 */
	uint32_t	rxdetect_mask_hi;	/* ports 32..63 */
	uint8_t		reset_attempts;
	uint8_t		msi_state;		/* 1 = MSI disabled, 2 = MSI-X disabled */
	uint8_t		wrc_ports;		/* ports whose stale WRC was cleared */
	char		line[256];
};

/* ------------------------------------------------------------------------- */
/* Tiny string builder (no snprintf in the kernel)                           */
/* ------------------------------------------------------------------------- */
struct Out
{
	char*		buf;
	uint32_t	cap;
	uint32_t	len;
};

static inline void out_char(Out& o, char c)
{
	if (o.len + 1u < o.cap) {
		o.buf[o.len] = c;
		o.buf[o.len + 1u] = 0;
	}
	++o.len;
}

static inline void out_str(Out& o, const char* s)
{
	if (!s)
		return;
	while (*s)
		out_char(o, *s++);
}

static inline void out_dec(Out& o, uint32_t v)
{
	char tmp[10];
	int n = 0;
	if (!v) {
		out_char(o, '0');
		return;
	}
	while (v && n < (int)sizeof tmp) {
		tmp[n++] = (char)('0' + (v % 10u));
		v /= 10u;
	}
	while (n--)
		out_char(o, tmp[n]);
}

static inline void out_hex(Out& o, uint32_t v, int digits)
{
	static const char kHex[] = "0123456789abcdef";
	out_str(o, "0x");
	if (v == 0u) {
		out_char(o, '0');
		return;
	}
	if (digits < 1)
		digits = 8;
	while (digits-- > 0)
		out_char(o, kHex[(v >> (digits * 4)) & 0xFu]);
}

static inline void out_kv(Out& o, const char* k, uint32_t v)
{
	out_char(o, ' ');
	out_str(o, k);
	out_char(o, '=');
	out_dec(o, v);
}

static inline void out_kvhex(Out& o, const char* k, uint32_t v, int digits)
{
	out_char(o, ' ');
	out_str(o, k);
	out_char(o, '=');
	out_hex(o, v, digits);
}

static inline void out_kvs(Out& o, const char* k, const char* v)
{
	out_char(o, ' ');
	out_str(o, k);
	out_char(o, '=');
	out_str(o, v);
}

/* ------------------------------------------------------------------------- */
/* Options / report helpers                                                  */
/* ------------------------------------------------------------------------- */
/*
 * The profile the kext runs by default since v2, and the reason it is this
 * small.
 *
 * On Renoir (1022:1639) the only thing the OS has to do to this controller
 * before the family driver binds is the PCI-PM plus legacy-support hand-off
 * Linux performs in pci-quirks.c:quirk_usb_handoff_xhci(): take OS ownership,
 * mask the BIOS SMIs, wait out CNR, clear USBCMD.RS and wait for HCH. There is
 * no register workaround to apply:
 *
 *   - neither GenericUSBXHCI nor either of its Ryzen forks contains FLADJ or
 *     any "no-op register" patch (grep for fladj/FrameLength over all three
 *     trees is empty), so the FLADJ 0x14 theory has no implementation behind
 *     it; FLADJ is an Intel PCI-config register anyway;
 *   - Linux has exactly one quirk for this device id, and it is not an
 *     initialisation quirk: XHCI_BROKEN_D3COLD_S2I (xhci-pci.c:346), i.e. the
 *     D3cold / system-to-idle path. That is why the D3->D0 settle delay lives
 *     on the PCI side (see pf_pci_prepare in the kext) and not here;
 *   - the fork that is reported to fix the boot hang does not reset, clean
 *     ports or touch rings at all: it fails its own start() before reaching
 *     ResetController() and leaves the controller to AppleUSBXHCIPCI.
 *
 * So the reset, the ring zeroing, the PORTSC rewrite and the MSI disable are
 * opt-in: AppleUSBXHCIPCI resets the controller itself when it attaches, and
 * a second, differently shaped reset only adds risk. -amdxhci_full restores
 * the v1 profile for bisecting.
 */
static inline void MinimalDefaults(Options* o)
{
	o->halt		= true;
	o->handoff	= true;
	o->reset	= false;
	o->ports	= false;
	o->msi		= false;
	o->portsc_wrc	= true;
	o->rxdetect_all	= false;
	o->dryrun	= false;
	o->flr		= false;
	o->no_force_handoff = false;
	o->cnr_ms	= 5000u;	/* Linux waits 5 s for CNR to clear  */
	o->halt_ms	= 100u;		/* XHCI_MAX_HALT_USEC is 100 ms     */
	o->reset_ms	= 1000u;
	o->handoff_ms	= 1000u;	/* Linux waits 1 s for BIOS_OWNED   */
	o->reset_retries = 1u;
	o->flr_ms	= 200u;
	o->d0_ms	= 120u;		/* Renoir D3->D0 settle, PCI side   */
	o->max_total_ms	= 8000u;
	o->log_level	= 1;
}

static inline void Defaults(Options* o)
{
	o->halt		= true;
	o->handoff	= true;
	o->reset	= true;
	o->ports	= true;
	o->msi		= true;
	o->portsc_wrc	= true;
	o->rxdetect_all	= false;
	o->dryrun	= false;
	o->flr		= false;
	o->no_force_handoff = false;
	o->cnr_ms	= 1200u;
	o->halt_ms	= 250u;
	o->reset_ms	= 1000u;
	o->handoff_ms	= 1000u;
	o->reset_retries = 2u;
	o->flr_ms	= 200u;
	o->max_total_ms	= 5000u;
	o->log_level	= 1;
	o->d0_ms	= 10u;
}

/* ------------------------------------------------------------------------- */
/* Low level helpers                                                         */
/* ------------------------------------------------------------------------- */
static inline uint32_t rd32(const Io& io, uint32_t off, bool* fault)
{
	if (off + 4u > io.bar_size) {
		*fault = true;
		return 0xFFFFFFFFu;
	}
	uint32_t v = io.read32(io.ctx, off, fault);
	if (v == 0xFFFFFFFFu)
		*fault = true;
	return v;
}

static inline void wr32(const Io& io, uint32_t off, uint32_t v)
{
	if (off + 4u <= io.bar_size)
		io.write32(io.ctx, off, v);
}

static inline uint8_t rd8(const Io& io, uint32_t off, bool* fault)
{
	if (off + 1u > io.bar_size) {
		*fault = true;
		return 0xFFu;
	}
	return io.read8(io.ctx, off, fault);
}

static inline void nap(const Io& io, uint32_t ms)
{
	if (ms)
		io.sleep_ms(io.ctx, ms);
}

static inline void say(const Io& io, const char* msg)
{
	if (io.log)
		io.log(io.ctx, msg);
}

/*
 * Poll a MMIO register until (v & mask) == target. Returns elapsed ms, or
 * kWaitTimeout when the budget ran out. Reads that fault abort immediately.
 */
enum { kWaitTimeout = 0xFFFFFFFFu };

static inline uint32_t wait_reg(const Io& io, uint32_t off, uint32_t mask,
				uint32_t target, uint32_t budget_ms, bool* fault)
{
	uint32_t start = io.spent_ms(io.ctx);
	for (;;) {
		bool f = false;
		uint32_t v = rd32(io, off, &f);
		if (f) {
			*fault = true;
			return io.spent_ms(io.ctx) - start;
		}
		if ((v & mask) == target)
			return io.spent_ms(io.ctx) - start;
		if (io.spent_ms(io.ctx) - start >= budget_ms)
			return kWaitTimeout;
		nap(io, 1u);
	}
}

/* ------------------------------------------------------------------------- */
/* Stage 1: is there a controller at all?                                    */
/* ------------------------------------------------------------------------- */
static inline bool Classify(const Io& io, Report* r)
{
	bool f = false;

	if (io.bar_size < 0x1000u) {
		r->flags |= kFlagPhantom;
		return false;
	}

	uint32_t cap0 = rd32(io, kRegCapBase, &f);	/* CapLength + HCIVersion */
	if (f) {
		r->flags |= kFlagPhantom;
		return false;
	}
	r->cap_length	= (uint8_t)(cap0 & 0xFFu);
	r->hci_version	= (uint16_t)((cap0 >> 16) & 0xFFFFu);

	uint32_t hcs1 = rd32(io, kRegHcsParams1, &f);
	if (f || hcs1 == 0u) {
		r->flags |= kFlagPhantom;
		return false;
	}
	r->num_slots	= (uint8_t)(hcs1 & 0xFFu);
	r->num_intrs	= (uint16_t)((hcs1 >> 8) & 0x7FFu);
	r->num_ports	= (uint8_t)((hcs1 >> 24) & 0xFFu);

	if (r->cap_length < kCapLengthMin || r->cap_length > kCapLengthMax) {
		r->flags |= kFlagPhantom;
		return false;
	}
	if (r->hci_version < kHciVersionMin || r->hci_version > kHciVersionMax) {
		r->flags |= kFlagPhantom;
		return false;
	}
	if (r->num_ports == 0u || r->num_ports > kMaxPorts || r->num_slots == 0u) {
		r->flags |= kFlagPhantom;
		return false;
	}
	if ((uint32_t)r->cap_length + 0x400u + (uint32_t)r->num_ports * kOpPortStride >
	    io.bar_size) {
		r->flags |= kFlagPhantom;
		return false;
	}

	/* The operational block must be readable too. */
	(void)rd32(io, (uint32_t)r->cap_length + kOpUsbSts, &f);
	if (f) {
		r->flags |= kFlagPhantom;
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* Stage 2: extended capabilities walk                                       */
/* ------------------------------------------------------------------------- */
static inline uint32_t find_legacy_cap(const Io& io, Report* r)
{
	bool f = false;
	uint32_t hcc = rd32(io, kRegHccParams, &f);
	if (f)
		return 0xFFFFFFFFu;
	uint32_t dword = (hcc >> 16) & 0xFFFFu;
	if (dword < 0x40u)
		return 0xFFFFFFFFu;

	uint32_t prev = 0u;
	for (unsigned i = 0u; i < (unsigned)kExtCapMaxWalk; ++i) {
		uint32_t off = dword << 2;
		if (off + 4u > io.bar_size)
			break;
		if (i && dword <= prev)		/* no forward progress: bail out */
			break;
		uint32_t d = rd32(io, off, &f);
		if (f)
			break;
		uint8_t id   = (uint8_t)(d & 0xFFu);
		uint8_t next = (uint8_t)((d >> 8) & 0xFFu);
		prev = dword;
		if (id == kExtCapLegacySup) {
			r->legs_off = off;
			return off;
		}
		if (!next)
			break;
		dword += next;
	}
	return 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------------- */
/* Stage 3: legacy support hand-off                                          */
/* ------------------------------------------------------------------------- */
static inline void do_handoff(const Io& io, const Options& opt, Report* r)
{
	uint32_t off = find_legacy_cap(io, r);
	if (off == 0xFFFFFFFFu) {
		r->flags |= kFlagLegacyMissing;
		return;
	}
	bool f = false;
	/*
	 * USBLEGSUP (BIOS_OWNED / OS_OWNED) *is* the first dword of the legacy
	 * capability structure: capId/next/capSpecific share it with the two
	 * semaphore bits. USBLEGCTLSTS is the second dword. Both offsets are
	 * relative to the structure, i.e. cap+0 and cap+4 -- Linux spells this
	 * XHCI_LEGACY_SUPPORT_OFFSET 0x00 / XHCI_LEGACY_CONTROL_OFFSET 0x04.
	 */
#define kLegSupRelOff	0u
#define kLegCtlRelOff	4u
	/* Mask every SMI enable first, so the firmware cannot re-arm itself. */
	uint32_t ctl = rd32(io, off + kLegCtlRelOff, &f);
	if (f) {
		r->flags |= kFlagHandoffTimeout;
		return;
	}
	wr32(io, off + kLegCtlRelOff, (ctl & kLegCtlPreserve) | kLegCtlSmiEvents);

	uint32_t sup = rd32(io, off + kLegSupRelOff, &f);
	if (f) {
		r->flags |= kFlagHandoffTimeout;
		return;
	}
	if (!(sup & kLegSupBiosOwned)) {
		if (!(sup & kLegSupOsOwned))
			wr32(io, off + kLegSupRelOff, sup | kLegSupOsOwned);
		return;
	}
	wr32(io, off + kLegSupRelOff, sup | kLegSupOsOwned);
	uint32_t waited = wait_reg(io, off + kLegSupRelOff, kLegSupBiosOwned, 0u,
				  opt.handoff_ms, &f);
	r->wait_handoff_ms = (waited == kWaitTimeout) ? opt.handoff_ms : waited;
	if (f) {
		r->flags |= kFlagHandoffTimeout;
		return;
	}
	if (waited == kWaitTimeout) {
		if (opt.no_force_handoff) {
			/* Leave the semaphore to the firmware: a forced clear while the
			 * firmware is still using the controller is what wedges some
			 * boards. Report the timeout and let AppleUSBXHCIPCI try. */
			r->flags |= kFlagHandoffTimeout;
			return;
		}
		/*
		 * BIOS did not let go. Clear the semaphore by hand and keep the
		 * OS-owned bit: the firmware SMI handler is already masked above,
		 * so nothing can raise it again.
		 */
		r->flags |= kFlagHandoffForced;
		wr32(io, off + kLegSupRelOff, (sup | kLegSupOsOwned) & ~kLegSupBiosOwned);
	}
#undef kLegSupRelOff
#undef kLegCtlRelOff
}

/* ------------------------------------------------------------------------- */
/* Stage 4/5: halt and reset                                                 */
/* ------------------------------------------------------------------------- */
static inline bool do_halt(const Io& io, const Options& opt, Report* r)
{
	bool f = false;
	uint32_t cmd = rd32(io, (uint32_t)r->cap_length + kOpUsbCmd, &f);
	if (f) {
		r->flags |= kFlagRegFault;
		return false;
	}
	if (cmd & kCmdReset) {
		r->flags |= kFlagUnsafeState;
		return false; /* never modify a command word during an unknown in-flight reset */
	}
	uint32_t quiet = cmd & ~(kCmdRunStop | kCmdIntEn | kCmdHsErrEn | kCmdWrapEvent);
	if (quiet != cmd)
		wr32(io, (uint32_t)r->cap_length + kOpUsbCmd, quiet);
	r->cmd_before = cmd;

	/* RS=0 is a request, not proof the controller has stopped. Always observe HCH. */
	uint32_t waited = wait_reg(io, (uint32_t)r->cap_length + kOpUsbSts,
				   kStsHalted, kStsHalted, opt.halt_ms, &f);
	r->wait_halt_ms = (waited == kWaitTimeout) ? opt.halt_ms : waited;
	if (f) {
		r->flags |= kFlagRegFault;
		return false;
	}
	if (waited == kWaitTimeout) {
		r->flags |= kFlagHaltTimeout;
		return false;
	}
	r->flags |= kFlagHalted;
	return true;
}

static inline void do_reset(const Io& io, const Options& opt, Report* r)
{
	/* Never let prior success metadata stand in for this reset attempt. */
	r->flags &= ~static_cast<uint32_t>(kFlagResetOk | kFlagRingsZeroed);
	r->reset_attempts = 0;
	r->wait_reset_ms = 0;
	uint32_t op = r->cap_length;
	bool f = false;
	uint32_t cmd = rd32(io, op + kOpUsbCmd, &f);
	uint32_t sts = rd32(io, op + kOpUsbSts, &f);
	if (f) {
		r->flags |= kFlagRegFault;
		return;
	}
	if ((cmd & (kCmdRunStop | kCmdReset)) || (sts & kStsNotReady) || !(sts & kStsHalted)) {
		r->flags |= kFlagUnsafeState;
		return;
	}

	/* Do not zero CRCR before reset. An uncompleted reset is not permission to retry. */
	r->reset_attempts = 1;
	wr32(io, op + kOpUsbCmd, cmd | kCmdReset);
	uint32_t waited = wait_reg(io, op + kOpUsbCmd, kCmdReset, 0u, opt.reset_ms, &f);
	r->wait_reset_ms = (waited == kWaitTimeout) ? opt.reset_ms : waited;
	if (f) {
		r->flags |= kFlagRegFault;
		return;
	}
	if (waited == kWaitTimeout) {
		r->flags |= kFlagResetTimeout;
		return; /* state unknown: no retry and no ring/port/MSI writes */
	}
	waited = wait_reg(io, op + kOpUsbSts, kStsNotReady, 0u, opt.cnr_ms, &f);
	r->wait_cnr_ms += (waited == kWaitTimeout) ? opt.cnr_ms : waited;
	if (f) {
		r->flags |= kFlagRegFault;
		return;
	}
	if (waited == kWaitTimeout) {
		r->flags |= kFlagCnrTimeout;
		return;
	}
	/* Reset completion does not carry an old Halted flag forward as live evidence. */
	cmd = rd32(io, op + kOpUsbCmd, &f);
	sts = rd32(io, op + kOpUsbSts, &f);
	if (f) {
		r->flags |= kFlagRegFault;
		return;
	}
	if ((cmd & (kCmdRunStop | kCmdReset)) || (sts & kStsNotReady) || !(sts & kStsHalted)) {
		r->flags |= kFlagUnsafeState;
		return;
	}
	r->flags |= kFlagResetOk;
}

/* ------------------------------------------------------------------------- */
/* Stage 6: leave no firmware DMA state behind                               */
/* ------------------------------------------------------------------------- */
static inline void do_zero_rings(const Io& io, Report* r)
{
	r->flags &= ~static_cast<uint32_t>(kFlagRingsZeroed);
	/* Only clean after this attempt reset successfully and live state remains quiescent. */
	if (!(r->flags & kFlagResetOk))
		return;
	uint32_t op = r->cap_length;
	bool f = false;
	uint32_t cmd = rd32(io, op + kOpUsbCmd, &f);
	uint32_t sts = rd32(io, op + kOpUsbSts, &f);
	if (f) {
		r->flags |= kFlagRegFault;
		return;
	}
	if ((cmd & (kCmdRunStop | kCmdReset)) || (sts & kStsNotReady) || !(sts & kStsHalted)) {
		r->flags |= kFlagUnsafeState;
		return;
	}
	wr32(io, op + kOpCrcrLo, 0u);
	wr32(io, op + kOpCrcrHi, 0u);
	wr32(io, op + kOpDcbaapLo, 0u);
	wr32(io, op + kOpDcbaapHi, 0u);
	wr32(io, op + kOpConfig, 0u);
	r->flags |= kFlagRingsZeroed;
}

/* ------------------------------------------------------------------------- */
/* Stage 6b: the one PORTSC quirk that has a source behind it                */
/* ------------------------------------------------------------------------- */
static inline void do_portsc_wrc(const Io& io, const Report* r, Report* out)
{
	/*
	 * GenericUSBXHCI does exactly this in InitializePorts()
	 * (GenericUSBXHCI/RootHub.cpp:557-571 of GUX-RyzenXHCIFix):
	 *
	 *     if (portSC & XHCI_PS_WRC)
	 *             Write32Reg(&prs[port].PortSC,
	 *                        (portSC & XHCI_PS_WRITEBACK_MASK) | XHCI_PS_WRC);
	 *
	 * A warm reset change latched by firmware survives into the OS: xHCI 1.1
	 * says PORTSC.WRC is only cleared by writing one, and a controller that
	 * still reports "warm reset completed" makes the next driver restart its
	 * port state machine for no reason. Nothing else in PORTSC is touched, so
	 * connection, enable, power and every other change bit stay exactly as
	 * firmware left them. There is no AMD FLADJ: FLADJ lives in Intel PCH PCI
	 * config space (GUX XHCIRegs.h:12-18 routes it at 0xD8 = USB3_PSSEN), so
	 * writing it on a Renoir part would be a guess, not a port.
	 */
	uint32_t op = r->cap_length;
	bool f = false;
	uint32_t fixed = 0u;
	uint32_t dead = 0u;

	for (uint32_t p = 0; p < (uint32_t)r->num_ports; ++p) {
		uint32_t off = op + kOpPortBase + p * kOpPortStride;
		uint32_t psc = rd32(io, off, &f);
		if (f)
			break;
		if (psc == 0u && ++dead == (uint32_t)r->num_ports) {
			/*
			 * Every PORTSC read back as zero: the register window is not
			 * live (function still in D3, or BAR0 not decoded yet). Say so
			 * instead of writing into a no-op register file.
			 */
			out->flags |= kFlagRegFault;
			break;
		}
		if (psc & kPortWarmRstChg) {
			wr32(io, off, (psc & kPortWriteBack) | kPortWarmRstChg);
			++fixed;
		}
	}
	if (fixed) {
		out->wrc_ports = (uint8_t)fixed;
		out->flags |= kFlagWrcFixed;
	}
}

/* ------------------------------------------------------------------------- */
/* Stage 7: status and port clean-up                                         */
/* ------------------------------------------------------------------------- */
static inline void do_ports(const Io& io, const Options& opt, Report* r)
{
	uint32_t op = r->cap_length;
	bool f = false;

	/* W1C the controller level change bits. */
	wr32(io, op + kOpUsbSts, kStsHsErr | kStsEventInt | kStsPortChange | kStsSaveRestErr);

	uint32_t cleared = 0u;
	for (uint32_t p = 0; p < (uint32_t)r->num_ports; ++p) {
		uint32_t off = op + kOpPortBase + p * kOpPortStride;
		uint32_t psc = rd32(io, off, &f);
		if (f) {
			r->flags |= kFlagSkew;
			break;
		}
		uint32_t pls = (psc >> 5) & 0xFu;
		uint32_t w = (psc & kPortWriteBack) | kPortChangeBits;
		bool stuck = (pls == kLinkPolling || pls == kLinkRecovery ||
			      pls == kLinkHotReset || pls == kLinkCompliance ||
			      pls == kLinkLoopback);
		if (stuck || opt.rxdetect_all) {
			w |= kPortLinkWrStrobe | ((uint32_t)kLinkRxDetect << 5);
			if (p < 32u)
				r->rxdetect_mask_lo |= (1u << p);
			else
				r->rxdetect_mask_hi |= (1u << (p - 32u));
			r->flags |= kFlagRxDetectForced;
		}
		wr32(io, off, w);
		++cleared;
	}
	if (cleared)
		r->flags |= kFlagPortsCleared;
}

/* ------------------------------------------------------------------------- */
/* Stage 7b: PCIe function level reset                                       */
/*                                                                           */
/* HCRST resets the xHCI core, but it does not touch everything the PCI      */
/* function owns: firmware may have left DMA bindings, MSI table state or    */
/* the port power state in a shape that survives a core reset. FLR is the    */
/* only reset that puts the whole function back to its post-hot-reset state, */
/* and on the AMD boards that hang it is the step nothing else performs.     */
/* It is off by default because a few firmware implementations advertise the */
/* capability and then wedge when it is used - enable it with -amdxhci_flr.  */
/* ------------------------------------------------------------------------- */
static inline void do_flr(const Io& io, const Options& opt, Report* r)
{
	uint8_t cap = (uint8_t)(io.cfg_read8(io.ctx, kPciCapPtr) & 0xFCu);

	for (int guard = 0; guard < 48 && cap >= 0x40u; ++guard) {
		uint8_t id   = io.cfg_read8(io.ctx, cap);
		uint8_t next = (uint8_t)(io.cfg_read8(io.ctx, (uint8_t)(cap + 1u)) & 0xFCu);

		if (id == kPciCapPcie) {
			uint8_t dcap = (uint8_t)(cap + 4u);	/* Device Capabilities */
			uint8_t dctl = (uint8_t)(cap + 8u);	/* Device Control */

			uint32_t caps = (uint32_t)io.cfg_read16(io.ctx, dcap) |
					((uint32_t)io.cfg_read16(io.ctx,
						(uint8_t)(dcap + 2u)) << 16);
			if (!(caps & (1u << 28))) {		/* no FLR */
				r->flags |= kFlagFlrSkipped;
				return;
			}

			uint16_t ctl = io.cfg_read16(io.ctx, dctl);
			io.cfg_write16(io.ctx, dctl, (uint16_t)(ctl | (1u << 15)));

			/* FLR must complete within 100 ms; poll a little longer. */
			uint32_t waited = 0;
			for (;;) {
				uint16_t v = io.cfg_read16(io.ctx, dctl);
				if (!(v & (1u << 15))) {
					r->flags |= kFlagFlrOk;
					r->wait_flr_ms = waited;
					return;
				}
				if (waited >= opt.flr_ms)
					break;
				io.sleep_ms(io.ctx, 10);
				waited += 10;
			}
			r->wait_flr_ms = waited;
			r->flags |= kFlagFlrTimeout;
			return;
		}
		if (!next || next == cap)
			break;
		cap = next;
	}
	r->flags |= kFlagFlrSkipped;
}

/* ------------------------------------------------------------------------- */
/* Stage 8: PCI level interrupt deconfiguration                              */
/* ------------------------------------------------------------------------- */
static inline void do_msi(const Io& io, Report* r)
{
	uint8_t cap = (uint8_t)(io.cfg_read8(io.ctx, kPciCapPtr) & 0xFCu);
	for (int guard = 0; guard < 48 && cap >= 0x40u; ++guard) {
		uint8_t id   = io.cfg_read8(io.ctx, cap);
		uint8_t next = (uint8_t)(io.cfg_read8(io.ctx, (uint8_t)(cap + 1u)) & 0xFCu);
		if (id == kPciCapMsi) {
			uint16_t mc = io.cfg_read16(io.ctx, (uint8_t)(cap + 2u));
			if (mc & 0x0001u) {
				io.cfg_write16(io.ctx, (uint8_t)(cap + 2u), (uint16_t)(mc & ~0x0001u));
				r->msi_state |= 1u;
			}
		} else if (id == kPciCapMsix) {
			uint16_t mc = io.cfg_read16(io.ctx, (uint8_t)(cap + 2u));
			if (mc & 0x8000u) {
				io.cfg_write16(io.ctx, (uint8_t)(cap + 2u), (uint16_t)(mc & ~0x8000u));
				r->msi_state |= 2u;
			}
		}
		if (!next || next == cap)
			break;
		cap = next;
	}
	if (r->msi_state)
		r->flags |= kFlagMsiOff;
}

/* ------------------------------------------------------------------------- */
/* Report line                                                               */
/* ------------------------------------------------------------------------- */
static inline void build_line(Report* r)
{
	Out o = { r->line, sizeof r->line, 0 };
	r->line[0] = 0;

	out_str(o, r->status == kStatusOk ? "ok" :
		   r->status == kStatusWarn ? "warn" : "bailed");
	out_char(o, ' ');
	out_hex(o, r->vendor, 4);
	out_char(o, ':');
	out_hex(o, r->device, 4);
	out_kvhex(o, "cap", r->cap_length, 2);
	out_kvhex(o, "ver", r->hci_version, 4);
	out_kv(o, "ports", r->num_ports);
	out_kv(o, "slots", r->num_slots);
	out_kvs(o, "mode", r->mode ? "min" : "full");
	if (r->legs_off != 0xFFFFFFFFu)
		out_kvhex(o, "legs", r->legs_off, 3);
	out_kvs(o, "ho", (r->flags & kFlagHandoffForced) ? "forced" :
			(r->flags & kFlagHandoffTimeout) ? "fail" :
			(r->flags & kFlagLegacyMissing) ? "none" : "ok");
	if (r->flags & (kFlagFlrOk | kFlagFlrTimeout))
		out_kvs(o, "flr", (r->flags & kFlagFlrTimeout) ? "fail" : "ok");
	if (r->flags & kFlagWrcFixed)
		out_kv(o, "wrc", r->wrc_ports);
	if (r->mode) {
		/* The minimal profile runs none of these three stages. */
		out_kvs(o, "rst", "skip");
		out_kvs(o, "rx", "skip");
		out_kvs(o, "msi", "skip");
	} else {
		out_kvs(o, "rst", (r->flags & kFlagResetOk) ? "ok" : "fail");
		if (r->flags & kFlagResetOk) {
			out_char(o, '/');
			out_dec(o, r->wait_reset_ms);
			out_str(o, "ms");
		}
		out_kvhex(o, "rx", r->rxdetect_mask_lo, 8);
		out_kvhex(o, "rxhi", r->rxdetect_mask_hi, 8);
		out_kv(o, "msi", r->msi_state);
	}
	out_kv(o, "t", r->total_ms);
	out_char(o, ' ');
	out_str(o, "flags=");
	out_hex(o, r->flags, 8);
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */
static inline Report Run(const Io& io, const Options& opt)
{
	Report r;
	{
		uint8_t* p = (uint8_t*)&r;
		for (uint32_t i = 0; i < (uint32_t)sizeof r; ++i)
			p[i] = 0;
	}
	r.vendor	= io.vendor;
	r.device	= io.device;
	r.bar_size	= io.bar_size;
	r.legs_off	= 0xFFFFFFFFu;
	r.status	= kStatusBailed;
	r.flags		= kFlagBailSafe;
	/*
	 * Profile marker for the report line. Minimal is derived from the
	 * three stages that rewrite state AppleUSBXHCIPCI is about to
	 * program itself, so -amdxhci_reset alone flips the label to full.
	 */
	r.mode		= (!opt.reset && !opt.ports && !opt.msi) ? 1u : 0u;

	if (!Classify(io, &r))
		goto out;
	r.flags &= ~kFlagBailSafe;
	r.status = kStatusOk;

	/*
	 * A dry run is a classification pass: it must not write one register even
	 * if the caller left the individual switches on. This is what makes the
	 * kext safe to load on a machine whose controller is fine, purely to prove
	 * that the match/start/report plumbing works.
	 */
	if (opt.dryrun)
		r.flags |= kFlagDryRun;

	if (opt.flr && !opt.dryrun)
		do_flr(io, opt, &r);

	{
		uint32_t op = r.cap_length;
		bool f = false;
		r.sts_before = rd32(io, op + kOpUsbSts, &f);
		if (f) {
			r.flags |= kFlagRegFault;
			goto done;
		}
	}

	/*
	 * The order is Linux's, not ours: legacy hand-off first
	 * (pci-quirks.c:1198-1226), then CNR (pci-quirks.c:1237), then halt
	 * (pci-quirks.c:1247-1254). Polling CNR before the firmware has let go
	 * of the controller is how a BIOS-owned xHC turns into a multi-second
	 * stall, and that stall is charged to the whole boot.
	 */
	if (opt.handoff && !opt.dryrun)
		do_handoff(io, opt, &r);

	if (!opt.dryrun && ((r.sts_before & kStsNotReady) || opt.reset)) {
		uint32_t op = r.cap_length;
		bool f = false;

		/* CNR must be clear before anything can be programmed. */
		uint32_t w = wait_reg(io, op + kOpUsbSts, kStsNotReady, 0u,
				      opt.cnr_ms, &f);
		r.wait_cnr_ms = (w == kWaitTimeout) ? opt.cnr_ms : w;
		if (f) {
			r.flags |= kFlagRegFault;
			goto done;
		}
		if (w == kWaitTimeout) {
			r.flags |= kFlagCnrTimeout;
			goto done; /* no programming while controller-not-ready remains set */
		}
	}

	if (opt.halt && !opt.dryrun) {
		/*
		 * Linux clears USBCMD.RS and waits for HCH unconditionally
		 * (pci-quirks.c:1247-1254); only the HCRST below belongs to the
		 * "reset" switch, which is what AppleUSBXHCIPCI does itself.
		 */
		if (!do_halt(io, opt, &r))
			goto done; /* no ring, reset, port or MSI writes without observed HCH */
		if (opt.reset) {
			do_reset(io, opt, &r);
			if (!(r.flags & kFlagResetOk) ||
			    (r.flags & (kFlagCnrTimeout | kFlagResetTimeout | kFlagRegFault)))
				goto done; /* reset/readiness is unknown: do not perform later cleanup */
			/*
			 * Only a profile that reset the controller may zero the ring
			 * pointers: doing it behind the family driver's back leaves a
			 * controller pointing at address zero if that driver does not
			 * reprogram them before the next hand-over.
			 */
			do_zero_rings(io, &r);
			if (!(r.flags & kFlagRingsZeroed))
				goto done;
		}
	}

	if (opt.portsc_wrc && !opt.dryrun)
		do_portsc_wrc(io, &r, &r);

	if (opt.ports && !opt.dryrun)
		do_ports(io, opt, &r);

	if (opt.msi && !opt.dryrun)
		do_msi(io, &r);

done:
	{
		uint32_t op = r.cap_length;
		bool f = false;
		r.cmd_after = rd32(io, op + kOpUsbCmd, &f);
		r.sts_after = rd32(io, op + kOpUsbSts, &f);
	}

	if (r.flags & (kFlagCnrTimeout | kFlagResetTimeout | kFlagHandoffTimeout |
		       kFlagRegFault | kFlagSkew | kFlagFlrTimeout | kFlagHaltTimeout | kFlagUnsafeState))
		r.status = kStatusWarn;
	else
		r.status = kStatusOk;

out:
	r.total_ms = io.spent_ms(io.ctx);
	build_line(&r);
	if (opt.log_level >= 1)
		say(io, r.line);
	return r;
}

} /* namespace amdxhci */

#endif /* AMDXHCI_PREFLIGHT_H */
