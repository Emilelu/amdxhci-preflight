/*
 * AMDXHCIPreflight.cpp
 *
 * A driver that owns nothing.
 *
 * On AMD platforms the xHC is handed over by firmware in an undefined state:
 * bus mastering may be off, the controller may be in D3, the legacy BIOS SMI
 * semaphore is very often still set, the command/event rings still point at
 * memory the firmware freed, and the ports may be sitting in Polling or
 * Compliance. AppleUSBXHCIPCI assumes it starts from a quiescent controller
 * and, when the leftovers are bad enough, spins forever waiting for a port
 * reset to complete - the boot hang that has been reported on AMD boards
 * since Sonoma.
 *
 * This kext probes the controller with a very high score, runs a bounded,
 * deterministic clean-up, then deliberately fails its own start() so IOKit
 * detaches it and starts the next candidate, which is AppleUSBXHCIPCI.
 * Returning false from start() withdraws a candidate, and that is exactly the
 * mechanism the GUX fork relies on today.
 *
 * It inherits from IOService and nothing else on purpose: subclassing
 * IOUSBController puts a vtable compiled against 10.x in front of a newer
 * kernel, and every release that grows that vtable turns an unrelated call
 * into a jump through garbage.
 *
 * Build: see build.sh and README.md.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IONVRAM.h>

/* boot-arg parsing moved between SDK releases; both spellings and no header
 * at all (CLT ships Kernel.framework without the pexpert prototypes) exist. */
#if defined(__has_include)
#  if __has_include(<pexpert/pexpert/boot.h>)
#    include <pexpert/pexpert/boot.h>
#  elif __has_include(<pexpert/boot.h>)
#    include <pexpert/boot.h>
#  endif
#endif
extern "C" int PE_parse_boot_argn(const char * arg_string, void * arg_ptr,
				  int max_arg_size);

#include "AMDXHCIPreflight.h"

#define super IOService

/* Same knobs as the patched fork: a kext has no debugger at boot. */
static void pf_options(amdxhci::Options* opt)
{
	uint32_t v;

	/*
	 * v2 default: the minimal Renoir profile (PCI PM, legacy hand-off, CNR,
	 * halt). -amdxhci_full restores the v1 profile, in which halt is
	 * followed by HCRST, ring zeroing, a PORTSC rewrite and a PCI-level MSI
	 * disable. Those three are opt-in now because AppleUSBXHCIPCI resets and
	 * reprograms the controller itself when it attaches: a second, different
	 * reset adds risk without adding state, and clearing MSI enables or the
	 * port change bits takes away state that driver expects to manage.
	 */
	amdxhci::MinimalDefaults(opt);
	if (PE_parse_boot_argn("-amdxhci_full", &v, sizeof v))
		amdxhci::Defaults(opt);
	if (PE_parse_boot_argn("-amdxhci_reset", &v, sizeof v))
		opt->reset = true;
	if (PE_parse_boot_argn("-amdxhci_ports", &v, sizeof v))
		opt->ports = true;
	if (PE_parse_boot_argn("-amdxhci_msi", &v, sizeof v))
		opt->msi = true;
	if (PE_parse_boot_argn("-amdxhci_nohalt", &v, sizeof v))
		opt->halt = false;
	if (PE_parse_boot_argn("-amdxhci_nohandoff", &v, sizeof v))
		opt->handoff = false;
	if (PE_parse_boot_argn("-amdxhci_noreset", &v, sizeof v))
		opt->reset = false;
	if (PE_parse_boot_argn("-amdxhci_noports", &v, sizeof v))
		opt->ports = false;
	if (PE_parse_boot_argn("-amdxhci_nomsi", &v, sizeof v))
		opt->msi = false;
	if (PE_parse_boot_argn("-amdxhci_nowrc", &v, sizeof v))
		opt->portsc_wrc = false;
	if (PE_parse_boot_argn("-amdxhci_wrc", &v, sizeof v))
		opt->portsc_wrc = true;
	if (PE_parse_boot_argn("-amdxhci_rxdetect_all", &v, sizeof v))
		opt->rxdetect_all = true;
	if (PE_parse_boot_argn("-amdxhci_dryrun", &v, sizeof v))
		opt->dryrun = true;
	if (PE_parse_boot_argn("-amdxhci_noforcehandoff", &v, sizeof v))
		opt->no_force_handoff = true;
	if (PE_parse_boot_argn("-amdxhci_flr", &v, sizeof v))
		opt->flr = true;
	if (PE_parse_boot_argn("-amdxhci_noflr", &v, sizeof v))
		opt->flr = false;
	if (PE_parse_boot_argn("amdxhci_flr_ms", &v, sizeof v) && v)
		opt->flr_ms = v;
	if (PE_parse_boot_argn("amdxhci_cnr_ms", &v, sizeof v) && v)
		opt->cnr_ms = v;
	if (PE_parse_boot_argn("amdxhci_reset_ms", &v, sizeof v) && v)
		opt->reset_ms = v;
	if (PE_parse_boot_argn("amdxhci_handoff_ms", &v, sizeof v) && v)
		opt->handoff_ms = v;
	if (PE_parse_boot_argn("amdxhci_d0_ms", &v, sizeof v) && v && v <= 5000U)
		opt->d0_ms = v;
	if (PE_parse_boot_argn("amdxhci_retries", &v, sizeof v) && v && v <= 8U)
		opt->reset_retries = v;
	if (PE_parse_boot_argn("amdxhci_log", &v, sizeof v))
		opt->log_level = static_cast<int>(v);
}

struct PfCtx
{
	IOPCIDevice*		device;
	volatile uint8_t*	base;
	uint32_t		size;
	uint32_t		spent;
};

static uint32_t pf_read32(void* ctx, uint32_t off, bool* fault)
{
	PfCtx* c = static_cast<PfCtx*>(ctx);
	uint32_t v;

	if (off + 4U > c->size) {
		*fault = true;
		return 0xFFFFFFFFU;
	}
	v = *reinterpret_cast<volatile uint32_t const*>(c->base + off);
	if (v == 0xFFFFFFFFU)
		*fault = true;
	return v;
}

static void pf_write32(void* ctx, uint32_t off, uint32_t val)
{
	PfCtx* c = static_cast<PfCtx*>(ctx);
	if (off + 4U <= c->size)
		*reinterpret_cast<volatile uint32_t*>(c->base + off) = val;
}

static uint8_t pf_read8(void* ctx, uint32_t off, bool* fault)
{
	PfCtx* c = static_cast<PfCtx*>(ctx);
	uint8_t v;

	if (off + 1U > c->size) {
		*fault = true;
		return 0xFFU;
	}
	v = *reinterpret_cast<volatile uint8_t const*>(c->base + off);
	if (v == 0xFFU)
		*fault = true;
	return v;
}

static uint8_t pf_cfg8(void* ctx, uint8_t off)
{
	return static_cast<PfCtx*>(ctx)->device->configRead8(off);
}

static uint16_t pf_cfg16(void* ctx, uint8_t off)
{
	return static_cast<PfCtx*>(ctx)->device->configRead16(off);
}

static void pf_cfgw16(void* ctx, uint8_t off, uint16_t val)
{
	static_cast<PfCtx*>(ctx)->device->configWrite16(off, val);
}

static void pf_sleep(void* ctx, uint32_t ms)
{
	PfCtx* c = static_cast<PfCtx*>(ctx);
	c->spent += ms;
	IOSleep(ms);
}

static uint32_t pf_spent(void* ctx)
{
	return static_cast<PfCtx*>(ctx)->spent;
}

static void pf_log(void* ctx, const char* msg)
{
	static_cast<void>(ctx);
	IOLog("AMDXHCIPreflight: %s\n", msg);
}

/*
 * Put the function in D0 and enable memory decoding.
 * Firmware frequently hands the controller over in D3, and touching the
 * registers in that state is what wedges a boot. Bus mastering is left
 * alone here: it is enabled later by AppleUSBXHCIPCI.
 */
static const char* pf_pci_prepare(IOPCIDevice* device, uint32_t d0_ms)
{
	uint16_t cmd = device->configRead16(kIOPCIConfigCommand);
	/* Memory space only: bus mastering is left to AppleUSBXHCIPCI. Enabling it here,
	 * while the firmware's rings may still point at freed memory, lets the controller
	 * DMA into them before it is quiesced -- a machine reset on some boards. */
	uint16_t want = static_cast<uint16_t>(cmd | kIOPCICommandMemorySpace);

	if (want != cmd)
		device->configWrite16(kIOPCIConfigCommand, want);

	UInt8 pmOff = 0;
	if (!device->findPCICapability(1U, &pmOff))
		return "no-pm-cap";

	uint8_t pmcsrOff = static_cast<uint8_t>(pmOff + 4U);
	uint16_t pmcsr = device->configRead16(pmcsrOff);
	uint16_t state = static_cast<uint16_t>(pmcsr & 3U);

	if (state == 0U)
		return "d0";

	device->configWrite16(pmcsrOff, static_cast<uint16_t>(pmcsr & ~3U));

	/*
	 * This delay is the one piece of Renoir-specific knowledge in the whole
	 * kext. Reading BAR0 too early after a D3 -> D0 transition returns ~0
	 * from every register, i.e. the controller looks like it has "no-op
	 * registers" or like a phantom device; it answers only once the
	 * transition has settled. AMD's own defect here is documented by the
	 * id: Linux flags exactly 1022:1639 with XHCI_BROKEN_D3COLD_S2I and
	 * stable carries "PCI: Increase D3 delay for AMD Renoir/Cezanne XHCI".
	 * 120 ms covers the delay those patches add; amdxhci_d0_ms overrides it.
	 */
	IOSleep(d0_ms ? d0_ms : 120U);

	/* Some functions lose the command word across the transition. */
	cmd = device->configRead16(kIOPCIConfigCommand);
	want = static_cast<uint16_t>(cmd | kIOPCICommandMemorySpace);
	if (want != cmd)
		device->configWrite16(kIOPCIConfigCommand, want);

	return state == 3U ? "d3hot->d0" : state == 2U ? "d2->d0" : "d1->d0";
}

/* Run the preflight and publish the result. Returns false when skipped. */
/*
 * Optional persistence is disabled by default: diagnostics must not wait for an
 * unpublished service in the controller's early matching path. Explicit opt-in
 * -amdxhci_nvram_report takes one snapshot of currently published services.
 * This does not put a deadline around setProperty or guarantee durable storage.
 * The compatibility key is shared by controllers and is not a boot identity.
 */
static void pf_publish_nvram(const char* line, uint32_t status, uint32_t flags)
{
	uint32_t v;
	if (!PE_parse_boot_argn("-amdxhci_nvram_report", &v, sizeof v))
		return;
	OSDictionary* matching = IOService::serviceMatching("IODTNVRAM");
	if (!matching)
		return;
	IOService* svc = IOService::copyMatchingService(matching);
	matching->release(); /* copyMatchingService does not consume the dictionary */
	IODTNVRAM* nvram = svc ? OSDynamicCast(IODTNVRAM, svc) : 0;
	char buf[256];
	OSString* s;
	if (!nvram) {
		if (svc)
			svc->release();
		return;
	}
	snprintf(buf, sizeof buf, "%s|st=%u|fl=0x%x", line, status, flags);
	s = OSString::withCString(buf);
	if (!s) {
		svc->release();
		return;
	}
	const OSSymbol* key = OSSymbol::withCStringNoCopy("amdxhci-result");
	if (key) {
		nvram->setProperty(key, s);
		key->release();
	}
	s->release();
	svc->release();
}

static bool pf_run(IOPCIDevice* device, amdxhci::Options opt)
{
	IOMemoryMap* map = device->mapDeviceMemoryWithIndex(0U);
	amdxhci::Io io;
	amdxhci::Report report;
	PfCtx ctx;
	const char* pm;

	if (!map || !map->getVirtualAddress()) {
		if (map)
			map->release();
		device->setProperty("amdxhci-preflight", "no BAR0 mapping");
		return false;
	}

	ctx.device	= device;
	ctx.base	= reinterpret_cast<volatile uint8_t*>(map->getVirtualAddress());
	ctx.size	= static_cast<uint32_t>(map->getLength());
	ctx.spent	= 0;

	io.ctx		= &ctx;
	io.read32	= pf_read32;
	io.write32	= pf_write32;
	io.read8	= pf_read8;
	io.cfg_read8	= pf_cfg8;
	io.cfg_read16	= pf_cfg16;
	io.cfg_write16	= pf_cfgw16;
	io.sleep_ms	= pf_sleep;
	io.spent_ms	= pf_spent;
	io.log		= pf_log;
	io.bar_size	= ctx.size;
	io.vendor	= device->configRead16(kIOPCIConfigVendorID);
	io.device	= device->configRead16(kIOPCIConfigDeviceID);

	device->setProperty("amdxhci-preflight-enabled", true);
	device->setProperty("amdxhci-version", AMDXHCI_PF_VERSION);
	device->setProperty("amdxhci-mode",
			    (opt.reset || opt.ports || opt.msi) ? "full" : "min");
	/*
	 * A dry run classifies the controller and publishes the report without a
	 * single MMIO or PCI-config write. That makes it safe on a machine whose
	 * controller is not the problem (any Intel box, for instance), which is
	 * how the whole chain - entry point, OSMetaClass registration, personality
	 * match, start(), report - can be proven before it is deployed on AMD.
	 */
	pm = "dryrun";
	if (!opt.dryrun) {
		/*
		 * D0 before the first BAR0 read, and settle afterwards: this is
		 * the step that makes a controller the firmware left in D3hot
		 * answer at all.
		 */
		pm = pf_pci_prepare(device, opt.d0_ms);
		device->setProperty("amdxhci-pm", pm);
		device->setProperty("amdxhci-d0-ms",
				    static_cast<unsigned long long>(opt.d0_ms), 32U);
	}
	report = amdxhci::Run(io, opt);

	device->setProperty("amdxhci-preflight", report.line);
	device->setProperty("amdxhci-status", static_cast<unsigned long long>(report.status), 32U);
	device->setProperty("amdxhci-flags", static_cast<unsigned long long>(report.flags), 32U);
	device->setProperty("amdxhci-ports", static_cast<unsigned long long>(report.num_ports), 32U);
	device->setProperty("amdxhci-legacy-cap", static_cast<unsigned long long>(report.legs_off), 32U);
	device->setProperty("amdxhci-reset-attempts",
			    static_cast<unsigned long long>(report.reset_attempts), 32U);
	device->setProperty("amdxhci-total-ms", static_cast<unsigned long long>(report.total_ms), 32U);
	device->setProperty("amdxhci-bar-bytes", static_cast<unsigned long long>(report.bar_size), 32U);
	device->setProperty("amdxhci-hci-version",
			    static_cast<unsigned long long>(report.hci_version), 32U);
	if (opt.dryrun)
		device->setProperty("amdxhci-dryrun", true);
	device->setProperty("amdxhci-flr",
			    !opt.flr ? "disabled" :
			    (report.flags & amdxhci::kFlagFlrOk) ? "ok" :
			    (report.flags & amdxhci::kFlagFlrTimeout) ? "timeout" : "not-supported");
	if (report.flags & amdxhci::kFlagPhantom)
		device->setProperty("amdxhci-phantom", true);

	IOLog("AMDXHCIPreflight: v" AMDXHCI_PF_VERSION " %s\n", report.line);
	map->release();
	if (!opt.dryrun)
		pf_publish_nvram(report.line, report.status, report.flags);
	return true;
}

class com_emilelu_AMDXHCIPreflight : public IOService
{
	OSDeclareDefaultStructors(com_emilelu_AMDXHCIPreflight)

public:
	virtual IOService*	probe(IOService* provider, SInt32* score);
	virtual bool		start(IOService* provider);
};

OSDefineMetaClassAndStructors(com_emilelu_AMDXHCIPreflight, IOService)

IOService* com_emilelu_AMDXHCIPreflight::probe(IOService* provider, SInt32* score)
{
	IOPCIDevice* device = OSDynamicCast(IOPCIDevice, provider);
	uint16_t vendor, devid;
	uint32_t v;
	bool any;
	bool anydev;

	if (!device)
		return 0;
	vendor = device->configRead16(kIOPCIConfigVendorID);
	devid = device->configRead16(kIOPCIConfigDeviceID);

	/*
	 * -amdxhci_anyvendor / -amdxhci_anydev exist only so the plumbing
	 * (entry point, class registration, personality match, start, report)
	 * can be exercised on a non-AMD or non-Renoir machine in dry-run mode.
	 * Without those arguments start() refuses to touch a controller that
	 * is not AMD's, so this cannot misfire.
	 */
	any    = PE_parse_boot_argn("-amdxhci_anyvendor", &v, sizeof v) != 0;
	anydev = PE_parse_boot_argn("-amdxhci_anydev", &v, sizeof v) != 0;

	/*
	 * Never probe a slot that does not answer, and touch no MMIO here: probe
	 * runs before access to the device is serialised, so every hardware
	 * access belongs in start().
	 */
	if (devid == 0xFFFFU)
		return 0;
	if (!any && vendor != 0x1022U)
		return 0;
	/*
	 * 1022:1639 is the Renoir / Lucienne / Cezanne xHCI, the device Linux
	 * calls PCI_DEVICE_ID_AMD_RENOIR_XHCI. Keep the device check even
	 * though Info.plist already primary-matches it: the plist is easier to
	 * get wrong than this line, and matching 1022:1633 (the GPU root port)
	 * or a 400-series chipset xHCI must never happen by accident.
	 */
	if (!anydev && devid != 0x1639U)
		return 0;

	if (score)
		*score = 10000;
	return this;
}

bool com_emilelu_AMDXHCIPreflight::start(IOService* provider)
{
	IOPCIDevice* device = OSDynamicCast(IOPCIDevice, provider);
	amdxhci::Options opt;
	uint32_t v;

	if (!device || !super::start(provider))
		return false;

	pf_options(&opt);

	/*
	 * -amdxhci_anyvendor lets probe() match elsewhere, but a real clean-up is
	 * only ever run on an AMD controller. Dry run is the only exception, and it
	 * writes nothing.
	 */
	if (device->configRead16(kIOPCIConfigVendorID) != 0x1022U && !opt.dryrun) {
		device->setProperty("amdxhci-preflight", "skipped: not an AMD controller");
		super::stop(provider);
		return false;
	}

	if (PE_parse_boot_argn("-amdxhci_off", &v, sizeof v))
		device->setProperty("amdxhci-preflight", "disabled by boot-arg");
	else
		pf_run(device, opt);

	device->setProperty("amdxhci-ran", true);

	/*
	 * Withdraw on purpose. IOKit keeps the losers of a match category in
	 * an ordered set and starts the next candidate when start() returns
	 * false (IOService.cpp:4180-4231), and because this personality leaves
	 * IOMatchCategory unset it shares the default category with
	 * AppleUSBXHCIPCI - so that driver is started immediately after this
	 * one withdraws. That is the whole mechanism: own the controller for
	 * the time it takes to make it reachable, then hand it back.
	 */
	super::stop(provider); /* balance successful super::start even when withdrawing on purpose */
	return false;
}
