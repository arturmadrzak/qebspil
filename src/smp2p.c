// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only X1E SMP2P boot diagnostics, inspired by CerteKim's
 * qebspil-stdpas commit e9c1d42132e5. SMEM layouts and lookup order
 * follow Linux drivers/soc/qcom/{smem,smp2p}.c.
 */
#include <efi.h>
#include <efilib.h>
#include <libfdt.h>
#include <string.h>

#include "external/lkfdt.h"
#include "qebspil.h"

#define SMEM_TOC_SIZE		4096
#define SMEM_TOC_HEADER		32
#define SMEM_TOC_ENTRY		48
#define SMEM_PART_HEADER	32
#define SMEM_ITEM_HEADER	16
#define SMEM_GLOBAL_HOST	0xfffe
#define SMEM_HOST_ANY		(~0U)
#define SMEM_GLOBAL_TOC		208
#define SMEM_ITEM_COUNT		512
#define SMP2P_INBOUND		0
#define SMP2P_OUTBOUND		1
#define SMP2P_MAGIC		0x504d5324
#define SMP2P_HEADER		20
#define SMP2P_ENTRY		20
#define SMP2P_MAX_ENTRIES	16
#define SMP2P_FATAL		(1U << 0)
#define SMP2P_READY		(1U << 1)
#define SMP2P_HANDOVER		(1U << 2)
#define SMP2P_STOP		(1U << 3)
#define POLL_MS			50
#define CRASH_REASON_LEN	96

#if QEBSPIL_WAIT_MS < 0 || QEBSPIL_WAIT_MS > 60000 || \
    QEBSPIL_CAPTURE_MS < 0 || QEBSPIL_CAPTURE_MS > 60000
#error "SMP2P wait/capture durations must be between 0 and 60000 ms"
#endif

struct smem_view {
	const volatile UINT8 *base;
	UINTN size;
};

struct smp2p_state {
	const char *detail;
	BOOLEAN header_present;
	UINT32 magic;
	UINT32 sender;
	UINT32 receiver;
	UINT32 entries;
	UINT32 value;
	UINT32 flags;
	UINT8 version;
};

struct dsp_diag {
	const char *compatible;
	const char *name;
	UINT32 pid;
	UINT32 item;
	UINT32 outbound_item;
	UINT32 crash_item;
	BOOLEAN configured;
	BOOLEAN attempted;
	BOOLEAN started;
	BOOLEAN seen_clear;
	EFI_STATUS last_status;
	struct smp2p_state last;
};

static struct smem_view smem;
static struct dsp_diag dsps[] = {
	{ .compatible = "qcom,x1e80100-adsp-pas", .name = "ADSP", .pid = 2, .crash_item = 423 },
	{ .compatible = "qcom,x1e80100-cdsp-pas", .name = "CDSP", .pid = 5, .crash_item = 601 },
};

/* UEFI must already expose SMEM at its physical address. No cache writes. */
static UINT32 read32(const volatile UINT8 *p)
{
	return *(const volatile UINT32 *)p;
}

static UINT32 read16(const volatile UINT8 *p)
{
	return *(const volatile UINT16 *)p;
}

static void read_barrier(void)
{
#ifdef __aarch64__
	__asm__ volatile("dmb oshld" ::: "memory");
#endif
}

static BOOLEAN contains(UINTN size, UINTN off, UINTN len)
{
	return off <= size && len <= size - off;
}

/* Return the exact SMEM item, never scan arbitrary memory for a magic value. */
static EFI_STATUS private_item(struct smem_view p, UINT32 cacheline,
			       UINT32 item, struct smem_view *out)
{
	UINTN lo, hi, pos, hdr, len, pad, data;

	lo = read32(p.base + 12);
	hi = read32(p.base + 16);
	read_barrier();
	if (lo < SMEM_PART_HEADER || lo > hi || hi > p.size ||
	    (lo & 3) || (hi & 3))
		return EFI_VOLUME_CORRUPTED;

	for (pos = SMEM_PART_HEADER; pos < lo; pos = data + len) {
		const volatile UINT8 *e = p.base + pos;

		if (!contains(lo, pos, SMEM_ITEM_HEADER) ||
		    read16(e) != 0xa5a5)
			return EFI_VOLUME_CORRUPTED;
		len = read32(e + 4);
		pad = read16(e + 8);
		data = pos + SMEM_ITEM_HEADER + read16(e + 10);
		if (!len || pad >= len || !contains(lo, data, len) ||
		    ((data | len) & 3))
			return EFI_VOLUME_CORRUPTED;
		if (read16(e + 2) == item) {
			*out = (struct smem_view){ p.base + data, len - pad };
			return EFI_SUCCESS;
		}
	}

	if (hi == p.size)
		return EFI_NOT_FOUND;
	if (!cacheline || (cacheline & (cacheline - 1)) || cacheline > p.size)
		return EFI_VOLUME_CORRUPTED;
	hdr = (SMEM_ITEM_HEADER + (UINTN)cacheline - 1) & ~((UINTN)cacheline - 1);
	pos = p.size;
	while (pos > hi) {
		const volatile UINT8 *e;

		if (pos - hi < hdr)
			return EFI_VOLUME_CORRUPTED;
		pos -= hdr;
		if (pos & 3)
			return EFI_VOLUME_CORRUPTED;
		e = p.base + pos;
		if (read16(e) != 0xa5a5)
			return EFI_VOLUME_CORRUPTED;
		len = read32(e + 4);
		pad = read16(e + 8);
		if (!len || pad >= len || len > pos - hi || (len & 3))
			return EFI_VOLUME_CORRUPTED;
		pos -= len;
		if (read16(e + 2) == item) {
			*out = (struct smem_view){ p.base + pos, len - pad };
			return EFI_SUCCESS;
		}
	}
	return EFI_NOT_FOUND;
}

static EFI_STATUS find_item(struct smem_view region, UINT32 pid, UINT32 item,
			   struct smem_view *out)
{
	const volatile UINT8 *toc, *entry, *global = NULL, *priv = NULL;
	UINT32 version, count, h0, h1, off, len;
	UINTN toc_off;

	if (region.size < 2 * SMEM_TOC_SIZE ||
	    read32(region.base + 192) != 1 || read32(region.base + 204))
		return EFI_NOT_READY;

	version = read32(region.base + 92) >> 16;
	if (version != 11 && version != 12)
		return EFI_UNSUPPORTED;

	toc_off = region.size - SMEM_TOC_SIZE;
	toc = region.base + toc_off;
	if (read32(toc) == 0x434f5424) { /* $TOC */
		count = read32(toc + 8);
		if (read32(toc + 4) != 1 ||
		    count > (SMEM_TOC_SIZE - SMEM_TOC_HEADER) / SMEM_TOC_ENTRY)
			return EFI_VOLUME_CORRUPTED;

		for (UINTN i = 0; i < count; i++) {
			entry = toc + SMEM_TOC_HEADER + i * SMEM_TOC_ENTRY;
			if (!read32(entry) || !read32(entry + 4))
				continue;

			h0 = read16(entry + 12);
			h1 = read16(entry + 14);
			if ((h0 == 0 && h1 == pid) || (h1 == 0 && h0 == pid)) {
				if (priv)
					return EFI_VOLUME_CORRUPTED;
				priv = entry;
			} else if (h0 == SMEM_GLOBAL_HOST && h1 == SMEM_GLOBAL_HOST) {
				if (global)
					return EFI_VOLUME_CORRUPTED;
				global = entry;
			}
		}
	} else if (version == 12) {
		return EFI_VOLUME_CORRUPTED;
	}

	/* Match the Linux lookup: private partition, else global partition/heap. */
	entry = priv ? priv : (version == 12 ? global : NULL);
	if (entry) {
		struct smem_view p;

		off = read32(entry);
		len = read32(entry + 4);
		if (!off || len < SMEM_PART_HEADER || ((off | len) & 3) ||
		    !contains(toc_off, off, len))
			return EFI_VOLUME_CORRUPTED;
		p = (struct smem_view){ region.base + off, len };
		if (read32(p.base) != 0x54525024 || /* $PRT */
		    read16(p.base + 4) != read16(entry + 12) ||
		    read16(p.base + 6) != read16(entry + 14) ||
		    read32(p.base + 8) != len)
			return EFI_VOLUME_CORRUPTED;
		return private_item(p, read32(entry + 16), item, out);
	}

	if (version == 12)
		return EFI_VOLUME_CORRUPTED; /* Required global partition missing */
	if (item >= SMEM_ITEM_COUNT ||
	    !contains(toc_off, SMEM_GLOBAL_TOC + item * 16, 16))
		return EFI_INVALID_PARAMETER;
	entry = region.base + SMEM_GLOBAL_TOC + item * 16;
	if (!read32(entry))
		return EFI_NOT_FOUND;
	read_barrier();
	off = read32(entry + 4);
	len = read32(entry + 8);
	if (!off || !len || (off & 3) || (read32(entry + 12) & ~3U) ||
	    !contains(toc_off, off, len))
		return EFI_VOLUME_CORRUPTED;
	*out = (struct smem_view){ region.base + off, len };
	return EFI_SUCCESS;
}

static EFI_STATUS read_item_state(struct smem_view region, UINT32 pid,
				  UINT32 item, BOOLEAN outbound,
				  struct smp2p_state *state)
{
	const char *name = outbound ? "master-kernel" : "slave-kernel";
	struct smem_view mailbox;
	const volatile UINT8 *p;
	EFI_STATUS status;
	UINT32 total, valid;

	*state = (struct smp2p_state){ 0 };
	status = find_item(region, pid, item, &mailbox);
	if (EFI_ERROR(status)) {
		state->detail = status == EFI_NOT_FOUND ? "item absent" : "SMEM lookup";
		return status;
	}

	p = mailbox.base;
	if (mailbox.size < SMP2P_HEADER) {
		state->detail = "short header";
		return EFI_VOLUME_CORRUPTED;
	}

	/* A nonzero version publishes the header and its initial entries. */
	state->version = p[4];
	read_barrier();
	state->header_present = TRUE;
	state->magic = read32(p);
	state->sender = read16(p + 8);
	state->receiver = read16(p + 10);
	state->flags = read32(p + 16);
	total = read16(p + 12);
	valid = read16(p + 14);
	state->entries = valid;
	read_barrier();

	if (!state->version) {
		state->detail = "version zero";
		return EFI_NOT_READY;
	}
	if (state->magic != SMP2P_MAGIC ||
	    state->sender != (outbound ? 0 : pid) ||
	    state->receiver != (outbound ? pid : 0)) {
		state->detail = "magic/PID mismatch";
		return EFI_VOLUME_CORRUPTED;
	}
	if (state->version > 2) {
		state->detail = "unsupported SMP2P version";
		return EFI_UNSUPPORTED;
	}
	if (total > SMP2P_MAX_ENTRIES || valid > total ||
	    !contains(mailbox.size, SMP2P_HEADER, valid * SMP2P_ENTRY)) {
		state->detail = "invalid entry bounds";
		return EFI_VOLUME_CORRUPTED;
	}

	for (UINTN i = 0; i < valid; i++) {
		const volatile UINT8 *e = p + SMP2P_HEADER + i * SMP2P_ENTRY;
		UINTN n, len = strlen(name) + 1;

		for (n = 0; n < len; n++)
			if (e[n] != (UINT8)name[n])
				break;

		if (n != len)
			continue;

		state->value = read32(e + 16);
		state->detail = "entry present";
		return EFI_SUCCESS;
	}
	state->detail = outbound ? "master-kernel absent" : "slave-kernel absent";
	return EFI_NOT_FOUND;
}

static EFI_STATUS read_state(struct smem_view region, UINT32 pid, UINT32 item,
			    struct smp2p_state *state)
{
	return read_item_state(region, pid, item, FALSE, state);
}

static struct dsp_diag *find_dsp(const struct pil *pil)
{
	for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++)
		if (!strcmp(pil->type->compatible, dsps[i].compatible))
			return &dsps[i];
	return NULL;
}

void smp2p_prepare(const void *dtb)
{
	int rmem, node;
	UINT32 addr, size, local, remote, item, outbound;

	smem = (struct smem_view){ 0 };
	for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++) {
		dsps[i].item = 0;
		dsps[i].outbound_item = 0;
		dsps[i].configured = FALSE;
		dsps[i].attempted = FALSE;
		dsps[i].started = FALSE;
		dsps[i].seen_clear = FALSE;
		dsps[i].last_status = EFI_NOT_READY;
		dsps[i].last = (struct smp2p_state){ 0 };
	}
	if (!QEBSPIL_WAIT_SMP2P || !dtb)
		return;

	/* Scope direct RAM reads to the known X1E reserved SMEM region. */
	rmem = fdt_path_offset(dtb, "/reserved-memory");
	if (rmem < 0)
		return;

	fdt_for_each_subnode(node, dtb, rmem) {
		if (fdt_node_check_compatible(dtb, node, "qcom,smem") ||
		    !lkfdt_node_is_available(dtb, node) ||
		    lkfdt_get_reg(dtb, rmem, node, &addr, &size))
			continue;
		if (addr != 0xffe00000U || size != 0x200000U)
			continue;
		smem = (struct smem_view){ (const volatile UINT8 *)(UINTN)addr, size };
		break;
	}
	if (!smem.base)
		return;

	for (node = fdt_next_node(dtb, -1, NULL); node >= 0;
	     node = fdt_next_node(dtb, node, NULL)) {
		if (fdt_node_check_compatible(dtb, node, "qcom,smp2p") ||
		    !lkfdt_node_is_available(dtb, node) ||
		    lkfdt_getprop_u32(dtb, node, "qcom,local-pid", &local) || local ||
		    lkfdt_getprop_u32(dtb, node, "qcom,remote-pid", &remote) ||
		    lkfdt_u32list_get(dtb, node, "qcom,smem", SMP2P_INBOUND, &item) ||
		    lkfdt_u32list_get(dtb, node, "qcom,smem", SMP2P_OUTBOUND, &outbound))
			continue;
		for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++) {
			if (remote != dsps[i].pid)
				continue;
			/* Like Linux: cell 0 is DSP -> AP; cell 1 is AP -> DSP. */
			dsps[i].item = item;
			dsps[i].outbound_item = outbound;
			dsps[i].configured = TRUE;
		}
	}
}

static void sample(struct dsp_diag *dsp, const char *stage, BOOLEAN always)
{
	struct smp2p_state now = { .detail = "no DTB configuration" };
	EFI_STATUS status = EFI_NOT_FOUND;

	if (dsp->configured)
		status = read_state(smem, dsp->pid, dsp->item, &now);
	if (!EFI_ERROR(status)) {
		if (!(now.value & SMP2P_READY))
			dsp->seen_clear = TRUE;
		/* Do not count an old lite READY as proof of full startup. */
		if (always || dsp->last_status != status ||
		    dsp->last.value != now.value || dsp->last.flags != now.flags ||
		    dsp->last.version != now.version)
			Print(u"qebspil: %a %a v%d 0x%08x flags=0x%x R=%d H=%d F=%d S=%d\n",
			      dsp->name, stage, now.version, now.value, now.flags,
			      !!(now.value & SMP2P_READY), !!(now.value & SMP2P_HANDOVER),
			      !!(now.value & SMP2P_FATAL), !!(now.value & SMP2P_STOP));
	} else if (always || dsp->last_status != status ||
		   dsp->last.detail != now.detail ||
		   dsp->last.version != now.version ||
		   dsp->last.entries != now.entries ||
		   dsp->last.flags != now.flags ||
		   dsp->last.magic != now.magic ||
		   dsp->last.sender != now.sender ||
		   dsp->last.receiver != now.receiver) {
		Print(u"qebspil: %a %a inbound %d: %r (%a)\n",
		      dsp->name, stage, dsp->item, status, now.detail);
		if (now.header_present)
			Print(u"qebspil:   magic=%08x v%d %d->%d n=%d flags=%x\n",
			      now.magic, now.version, now.sender, now.receiver,
			      now.entries, now.flags);
	}
	dsp->last_status = status;
	dsp->last = now;
}

/* Observe the AP-owned mailbox too; never reset or negotiate it here. */
static void sample_outbound(const struct dsp_diag *dsp, const char *stage)
{
	struct smp2p_state out;
	EFI_STATUS status;

	if (!dsp->configured)
		return;

	status = read_item_state(smem, dsp->pid, dsp->outbound_item, TRUE, &out);
	if (out.header_present)
		Print(u"qebspil: %a %a AP->DSP %d v%d %d->%d n=%d flags=%x master=%x (%a)\n",
		      dsp->name, stage, dsp->outbound_item, out.version,
		      out.sender, out.receiver, out.entries, out.flags,
		      out.value, out.detail);
	else
		Print(u"qebspil: %a %a AP->DSP %d: %r (%a)\n",
		      dsp->name, stage, dsp->outbound_item, status, out.detail);
}

/*
 * The Linux q6v5 watchdog/fatal handlers read these global SMEM items.
 * A reason string can survive a DSP restart; report it as a snapshot,
 * not as proof that the current full image has crashed.
 */
static EFI_STATUS read_crash_reason(struct smem_view region, UINT32 item,
				   char reason[CRASH_REASON_LEN + 1],
				   BOOLEAN *truncated)
{
	struct smem_view msg;
	EFI_STATUS status;
	UINTN i;

	reason[0] = 0;
	*truncated = FALSE;
	status = find_item(region, SMEM_HOST_ANY, item, &msg);
	if (EFI_ERROR(status))
		return status;

	for (i = 0; i < msg.size && i < CRASH_REASON_LEN; i++) {
		UINT8 c = msg.base[i];

		if (!c)
			break;

		reason[i] = c >= 32 && c <= 126 ? (char)c : '?';
	}
	reason[i] = 0;
	*truncated = i == CRASH_REASON_LEN && i < msg.size && msg.base[i];
	return EFI_SUCCESS;
}

static void sample_crash_reason(const struct dsp_diag *dsp, const char *stage)
{
	char reason[CRASH_REASON_LEN + 1];
	BOOLEAN truncated;
	EFI_STATUS status;

	if (!dsp->configured)
		return;

	status = read_crash_reason(smem, dsp->crash_item, reason, &truncated);
	if (EFI_ERROR(status))
		Print(u"qebspil: %a %a crash item %d: %r\n",
		      dsp->name, stage, dsp->crash_item, status);
	else
		Print(u"qebspil: %a %a crash item %d: %a%a\n",
		      dsp->name, stage, dsp->crash_item, reason[0] ? reason : "(empty)",
		      truncated ? "..." : "");
}

void smp2p_before_start(const struct pil *pil)
{
	struct dsp_diag *dsp = find_dsp(pil);

	if (!QEBSPIL_WAIT_SMP2P || !dsp)
		return;
	dsp->attempted = TRUE;
	if (!dsp->configured)
		Print(u"qebspil: %a SMP2P configuration unavailable in DTB\n", dsp->name);
	else
		Print(u"qebspil: %a SMP2P inbound %d outbound %d PID %d\n",
		      dsp->name, dsp->item, dsp->outbound_item, dsp->pid);
	sample(dsp, "before start", TRUE);
	sample_outbound(dsp, "before");
	sample_crash_reason(dsp, "before");
	/* A previously absent CDSP item can be freshly published on startup. */
	if (dsp->configured && dsp->last_status == EFI_NOT_FOUND)
		dsp->seen_clear = TRUE;
}

void smp2p_after_lite_stop(const struct pil *pil)
{
	struct dsp_diag *dsp = find_dsp(pil);

	if (QEBSPIL_WAIT_SMP2P && dsp && dsp->attempted) {
		sample(dsp, "after lite stop", TRUE);
		if (dsp->configured && dsp->last_status == EFI_NOT_FOUND)
			dsp->seen_clear = TRUE;
		sample_outbound(dsp, "after lite stop");
	}
}

void smp2p_after_start(const struct pil *pil, EFI_STATUS status)
{
	struct dsp_diag *dsp = find_dsp(pil);

	if (!QEBSPIL_WAIT_SMP2P || !dsp || !dsp->attempted)
		return;
	dsp->started = !EFI_ERROR(status);
	if (!dsp->started)
		Print(u"qebspil: %a PAS startup failed: %r\n", dsp->name, status);
	sample(dsp, "after PAS start", TRUE);
	sample_outbound(dsp, "after PAS");
}

/* Linux qcom_pas_attach() checks READY, FATAL and STOP, not HANDOVER. */
static const char *attach_state(const struct dsp_diag *dsp)
{
	if (EFI_ERROR(dsp->last_status))
		return "UNKNOWN";
	if (dsp->last.value & (SMP2P_FATAL | SMP2P_STOP))
		return "NO (fatal/stop)";
	return dsp->last.value & SMP2P_READY ? "YES" : "NO (ready low)";
}

static BOOLEAN ready(const struct dsp_diag *dsp)
{
	return dsp->started && dsp->seen_clear && !EFI_ERROR(dsp->last_status) &&
	       (dsp->last.value & (SMP2P_FATAL | SMP2P_READY | SMP2P_HANDOVER | SMP2P_STOP)) ==
	       (SMP2P_READY | SMP2P_HANDOVER);
}

/* This is an EBS callback, not a way to veto ExitBootServices. */
BOOLEAN smp2p_wait_for_remotes(void)
{
	BOOLEAN attempted = FALSE, pending;
	const UINTN timeout = QEBSPIL_WAIT_MS;
	UINTN waited = 0;

	for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++)
		attempted |= dsps[i].attempted;
	if (!attempted)
		return FALSE;

	Print(u"qebspil: Waiting up to %d ms for fresh DSP READY + HANDOVER\n",
	      (UINT32)QEBSPIL_WAIT_MS);
	for (;;) {
		pending = FALSE;
		for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++) {
			struct dsp_diag *dsp = &dsps[i];

			if (!dsp->started || !dsp->configured)
				continue;
			sample(dsp, "poll", FALSE);
			if (!ready(dsp))
				pending = TRUE;
		}
		if (!pending || waited >= timeout)
			break;
		{
			UINTN delay = timeout - waited;
			EFI_STATUS status;

			if (delay > POLL_MS)
				delay = POLL_MS;
			status = BS->Stall(delay * 1000);
			if (EFI_ERROR(status)) {
				Print(u"qebspil: SMP2P wait interrupted: %r\n", status);
				break;
			}
			waited += delay;
		}
	}

	for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++) {
		if (!dsps[i].attempted)
			continue;

		sample_outbound(&dsps[i], "settled");
		sample_crash_reason(&dsps[i], "settled");
		Print(u"qebspil: %a after %d ms: attach=%a fresh=%a (clear/absent=%d)\n",
		      dsps[i].name, (UINT32)waited, attach_state(&dsps[i]),
		      ready(&dsps[i]) ? "VERIFIED" : "NOT VERIFIED",
		      dsps[i].seen_clear);
	}

	Print(u"qebspil: Log capture pause: %d ms\n", (UINT32)QEBSPIL_CAPTURE_MS);
	if (QEBSPIL_CAPTURE_MS && EFI_ERROR(BS->Stall((UINTN)QEBSPIL_CAPTURE_MS * 1000)))
		Print(u"qebspil: Capture pause failed\n");

	for (UINTN i = 0; i < ARRAY_SIZE(dsps); i++) {
		if (!dsps[i].attempted)
			continue;
		sample(&dsps[i], "final", TRUE);
		sample_outbound(&dsps[i], "final");
		if (!ready(&dsps[i]))
			sample_crash_reason(&dsps[i], "final");
		Print(u"qebspil: %a final: attach=%a fresh=%a\n",
		      dsps[i].name, attach_state(&dsps[i]),
		      ready(&dsps[i]) ? "VERIFIED" : "NOT VERIFIED");
	}
	Print(u"qebspil: Continuing to OS (diagnostics only)\n");
	return TRUE;
}
