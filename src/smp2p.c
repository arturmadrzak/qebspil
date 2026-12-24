// SPDX-License-Identifier: GPL-2.0-only
/*
 * Latitude 7455 ADSP restart acknowledgment, inspired by CerteKim's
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
#define SMEM_GLOBAL_TOC		208
#define SMEM_ITEM_COUNT		512
#define SMP2P_INBOUND		0
#define SMP2P_OUTBOUND		1
#define SMP2P_MAGIC		0x504d5324
#define SMP2P_HEADER		20
#define SMP2P_ENTRY		20
#define SMP2P_MAX_ENTRIES	16
#define SMP2P_FEATURE_SSR_ACK	(1U << 0)
#define SMP2P_RESTART_DONE	(1U << 0)
#define SMP2P_RESTART_ACK	(1U << 1)
#define SMP2P_FATAL		(1U << 0)
#define SMP2P_READY		(1U << 1)
#define SMP2P_HANDOVER		(1U << 2)
#define SMP2P_STOP		(1U << 3)
#define POLL_MS			50
#define TIMEOUT_MS		10000

struct smem_view {
	const volatile UINT8 *base;
	UINTN size;
};

struct smp2p_state {
	UINT32 magic;
	UINT32 sender;
	UINT32 receiver;
	UINT32 entries;
	UINT32 capacity;
	UINT32 features;
	UINT32 value;
	UINT32 flags;
	UINT8 version;
};

static struct smem_view smem;

/* UEFI must already expose SMEM at its physical address. */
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
#if defined(__aarch64__) && !defined(QEBSPIL_HOST_TEST)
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

static EFI_STATUS read_mailbox_state(struct smem_view mailbox, UINT32 pid,
				     BOOLEAN outbound,
				     struct smp2p_state *state)
{
	const char *name = outbound ? "master-kernel" : "slave-kernel";
	const volatile UINT8 *p = mailbox.base;
	UINT32 total, valid;

	*state = (struct smp2p_state){ 0 };
	if (mailbox.size < SMP2P_HEADER) {
		return EFI_VOLUME_CORRUPTED;
	}

	/* A nonzero version publishes the header and its initial entries. */
	state->version = p[4];
	read_barrier();
	state->magic = read32(p);
	state->features = read32(p + 4) >> 8;
	state->sender = read16(p + 8);
	state->receiver = read16(p + 10);
	state->flags = read32(p + 16);
	total = read16(p + 12);
	valid = read16(p + 14);
	state->entries = valid;
	state->capacity = total;
	read_barrier();

	if (!state->version) {
		return EFI_NOT_READY;
	}
	if (state->magic != SMP2P_MAGIC ||
	    state->sender != (outbound ? 0 : pid) ||
	    state->receiver != (outbound ? pid : 0)) {
		return EFI_VOLUME_CORRUPTED;
	}
	if (state->version > 2) {
		return EFI_UNSUPPORTED;
	}
	if (total > SMP2P_MAX_ENTRIES || valid > total ||
	    !contains(mailbox.size, SMP2P_HEADER, valid * SMP2P_ENTRY)) {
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
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}

/*
 * Dell Latitude 7455 only. Use Linux's IPCC SEND_ID
 * register and the ADSP SMP2P mailbox channel from hamoa.dtsi.
 * No receive-status reads (they may clear interrupts), no register
 * configuration, no SMEM allocation, and no writes to DSP-owned data.
 */
#define X1E_IPCC_BASE		0x00408000U
#define X1E_IPCC_SIZE		0x1000U
#define IPCC_SEND_ID		0x0cU
#define IPCC_LPASS		3U
#define IPCC_SMP2P		2U

static volatile UINT32 *adsp_doorbell;
static BOOLEAN adsp_gcd_mapping;
static const char ipcc_map_absent[] = "IPCC range absent from EFI memory map";

static void publish_barrier(void)
{
#if defined(__aarch64__) && !defined(QEBSPIL_HOST_TEST)
	__asm__ volatile("dsb oshst" ::: "memory");
#endif
}

/* The memory map is checked before EBS, never allocate from late EBS. */
static const char *ipcc_map_error(UINT32 addr, UINT32 size)
{
	EFI_MEMORY_DESCRIPTOR *map;
	UINTN count, key, stride;
	UINT32 version;
	const char *detail = ipcc_map_absent;

	map = LibMemoryMap(&count, &key, &stride, &version);
	if (!map)
		return "EFI memory map unavailable";

	if (stride < sizeof(*map)) {
		detail = "invalid EFI memory descriptor size";
	} else {
		for (UINTN i = 0; i < count; i++) {
			EFI_MEMORY_DESCRIPTOR *d = (void *)((UINT8 *)map + i * stride);
			UINT64 off;

			if (addr < d->PhysicalStart)
				continue;
			off = (UINT64)addr - d->PhysicalStart;
			if ((off + size - 1) / EFI_PAGE_SIZE >= d->NumberOfPages)
				continue;
			if (d->Type != EfiMemoryMappedIO)
				detail = "IPCC range is not EFI MMIO";
			else if (d->Attribute & (EFI_MEMORY_RP | EFI_MEMORY_WP | EFI_MEMORY_RO))
				detail = "IPCC EFI MMIO is access-protected";
			else if (d->VirtualStart && d->VirtualStart != d->PhysicalStart)
				detail = "IPCC EFI MMIO is not identity mapped";
			else {
				detail = NULL;
				break;
			}
		}
	}
	FreePool(map);
	return detail;
}

/*
 * PI DXE Services prefix (PI specification, UEFI System Table).
 * gnu-efi does not provide these PI declarations. Only use the read-only
 * GetMemorySpaceDescriptor service; never add or change a mapping here.
 */
#define DXE_SERVICES_SIGNATURE 0x565245535f455844ULL
#define GCD_MEMORY_MAPPED_IO 3U
static EFI_GUID dxe_services_guid =
	{ 0x05ad34ba, 0x6f02, 0x4214, {0x95,0x2e,0x4d,0xa0,0x39,0x8e,0x2b,0xb9} };

struct gcd_descriptor {
	EFI_PHYSICAL_ADDRESS base;
	UINT64 length;
	UINT64 capabilities;
	UINT64 attributes;
	UINT32 type;
	EFI_HANDLE image;
	EFI_HANDLE device;
};

struct dxe_services_prefix {
	EFI_TABLE_HEADER header;
	VOID (EFIAPI *unused[4])(VOID);
	EFI_STATUS (EFIAPI *get_memory_space_descriptor)(EFI_PHYSICAL_ADDRESS,
							 struct gcd_descriptor *);
};

static const char *ipcc_gcd_error(UINT32 addr, UINT32 size)
{
	struct dxe_services_prefix *dxe = NULL;
	struct gcd_descriptor d = { 0 };
	EFI_STATUS status;
	UINT64 off;

	status = LibGetSystemConfigurationTable(&dxe_services_guid, (VOID **)&dxe);
	if (EFI_ERROR(status) || !dxe)
		return "DXE GCD service unavailable";
	if (dxe->header.Signature != DXE_SERVICES_SIGNATURE ||
	    dxe->header.HeaderSize < sizeof(*dxe) || !dxe->get_memory_space_descriptor)
		return "invalid DXE services table";

	status = dxe->get_memory_space_descriptor(addr, &d);
	if (EFI_ERROR(status))
		return "IPCC missing in DXE GCD map";

	if (addr < d.base)
		return "invalid IPCC GCD range";
	off = addr - d.base;
	if (off > d.length || size > d.length - off)
		return "IPCC GCD range incomplete";
	if (d.type != GCD_MEMORY_MAPPED_IO)
		return "IPCC GCD range not MMIO";
	if (d.attributes & (EFI_MEMORY_RP | EFI_MEMORY_WP | EFI_MEMORY_RO))
		return "IPCC GCD MMIO access-protected";
	return NULL;
}

/* PAR_EL1 success format: PA[51:12], ATTR[63:56] (Arm DDI 0487). */
static const char *ipcc_par_error(UINT64 par, UINT32 addr)
{
	UINT8 attr = par >> 56;

	if (par & 1)
		return "IPCC stage-1 write translation fault";
	if ((par & 0x000ffffffffff000ULL) != ((UINT64)addr & ~0xfffULL))
		return "IPCC stage-1 translation not identity";
	/* Accept only architectural Device memory encodings. */
	if (attr != 0x00 && attr != 0x04 && attr != 0x08 && attr != 0x0c)
		return "IPCC stage-1 mapping not Device memory";
	return NULL;
}

/*
 * Query the existing translation, not the device. At EL1 this validates
 * stage 1 only: the hypervisor/interconnect may still reject an access.
 * Do not change MMU configuration, MAIR, or mappings.
 */
static const char *ipcc_translation_error(UINT32 addr)
{
#if defined(__aarch64__) && !defined(QEBSPIL_HOST_TEST)
	UINT64 el, sctlr, par, saved, daif;
	UINT64 va = addr;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	if (el == 4)
		__asm__ volatile("mrs %0, SCTLR_EL1" : "=r"(sctlr));
	else if (el == 8)
		__asm__ volatile("mrs %0, SCTLR_EL2" : "=r"(sctlr));
	else
		return "unsupported UEFI exception level";
	if (!(sctlr & 1))
		return "UEFI stage-1 MMU disabled";

	/*
	 * Keep PAR private during the translation, as ARM64 Linux does.
	 * Restore the original PAR and interrupt-mask state immediately.
	 */
	if (el == 4)
		__asm__ volatile(
			"mrs %0, daif\n"
			"msr daifset, #3\n"
			"mrs %1, par_el1\n"
			"at s1e1w, %3\n"
			"isb\n"
			"mrs %2, par_el1\n"
			"msr par_el1, %1\n"
			"msr daif, %0\n"
			"isb"
			: "=&r"(daif), "=&r"(saved), "=&r"(par) : "r"(va) : "memory");
	else
		__asm__ volatile(
			"mrs %0, daif\n"
			"msr daifset, #3\n"
			"mrs %1, par_el1\n"
			"at s1e2w, %3\n"
			"isb\n"
			"mrs %2, par_el1\n"
			"msr par_el1, %1\n"
			"msr daif, %0\n"
			"isb"
			: "=&r"(daif), "=&r"(saved), "=&r"(par) : "r"(va) : "memory");
	return ipcc_par_error(par, addr);
#else
	(void)addr;
	(void)ipcc_par_error;
	return "ARM64 write-translation probe unavailable";
#endif
}

static void adsp_ack_prepare(const void *dtb, int node)
{
	const char *error;
	UINT32 phandle, client, signal, cells, addr, size;
	int ipcc, parent;

	if (lkfdt_u32list_get(dtb, node, "mboxes", 0, &phandle) ||
	    lkfdt_u32list_get(dtb, node, "mboxes", 1, &client) ||
	    lkfdt_u32list_get(dtb, node, "mboxes", 2, &signal) ||
	    client != IPCC_LPASS || signal != IPCC_SMP2P)
		return;

	ipcc = fdt_node_offset_by_phandle(dtb, phandle);
	if (ipcc < 0 || fdt_node_check_compatible(dtb, ipcc, "qcom,x1e80100-ipcc") ||
	    !lkfdt_node_is_available(dtb, ipcc) ||
	    lkfdt_getprop_u32(dtb, ipcc, "#mbox-cells", &cells) || cells != 2)
		return;
	parent = fdt_parent_offset(dtb, ipcc);
	if (parent < 0 || lkfdt_get_reg(dtb, parent, ipcc, &addr, &size) ||
	    addr != X1E_IPCC_BASE || size != X1E_IPCC_SIZE)
		return;

	error = ipcc_map_error(addr, size);
	/* Boot-only MMIO can be absent from GetMemoryMap(). Never override
	 * a conflicting/protected EFI descriptor using the GCD fallback.
	 */
	if (error == ipcc_map_absent) {
		error = ipcc_gcd_error(addr, size);
		if (!error) {
			error = ipcc_translation_error(addr + IPCC_SEND_ID);
			adsp_gcd_mapping = !error;
		}
	}
	if (error) {
		Print(u"qebspil: ADSP restart acknowledgment skipped: %a\n", error);
		return;
	}

	adsp_doorbell = (volatile UINT32 *)(UINTN)(addr + IPCC_SEND_ID);
}

/*
 * Update only the AP-owned slot after validating both current headers.
 * Return a reason on every no-write path, NULL after publishing.
 */
static const char *adsp_publish_ack(struct smem_view in, struct smem_view out,
				    BOOLEAN recheck_mapping)
{
	static const char master[] = "master-kernel";
	struct smp2p_state ri, ro;
	EFI_STATUS status;
	UINT32 flags, features;
	volatile UINT8 *p;

	/* Keep the AP write completely outside the DSP-owned item. */
	if (!in.base || !out.base || ((UINTN)in.base & 3) ||
	    ((UINTN)out.base & 3) ||
	    ((UINTN)in.base <= (UINTN)out.base ?
	     (UINTN)out.base - (UINTN)in.base < in.size :
	     (UINTN)in.base - (UINTN)out.base < out.size))
		return "invalid or overlapping mailboxes";
	if (out.size < SMP2P_HEADER + SMP2P_MAX_ENTRIES * SMP2P_ENTRY)
		return "AP mailbox too small for Linux reuse";

	if (EFI_ERROR(read_mailbox_state(in, 2, FALSE, &ri)))
		return "invalid or absent ADSP slave-kernel";
	status = read_mailbox_state(out, 2, TRUE, &ro);
	if (status != EFI_SUCCESS && status != EFI_NOT_FOUND)
		return "invalid AP mailbox";
	if (ri.version != 1 || ro.version != 1)
		return "not matching SMP2P v1";
	if (ri.value & (SMP2P_READY | SMP2P_FATAL | SMP2P_STOP))
		return "ADSP ready/fatal/stop bit set";
	features = ri.features & ro.features;
	if (!(features & SMP2P_FEATURE_SSR_ACK))
		return "SSR_ACK not mutually supported";
	if (!!(ri.flags & SMP2P_RESTART_DONE) == !!(ro.flags & SMP2P_RESTART_ACK))
		return "no pending restart acknowledgment";
	if (!ro.capacity || !contains(out.size, SMP2P_HEADER, ro.capacity * SMP2P_ENTRY))
		return "AP mailbox capacity invalid";
	if (status == EFI_NOT_FOUND && ro.entries)
		return "AP mailbox contains other entries";
	if (status == EFI_SUCCESS && (ro.entries != 1 || ro.value))
		return "AP mailbox already has active entries";

	/* Revalidate an existing GCD-backed translation before any write. */
	if (recheck_mapping) {
		const char *detail = ipcc_translation_error(X1E_IPCC_BASE + IPCC_SEND_ID);

		if (detail)
			return detail;
	}

	/* Only the observed Dell state (empty or idle master-kernel) is handled. */
	p = (volatile UINT8 *)out.base;
	if (status == EFI_NOT_FOUND) {
		for (UINTN i = 0; i < 16; i++)
			p[SMP2P_HEADER + i] = i < sizeof(master) ? master[i] : 0;
		*(volatile UINT32 *)(p + SMP2P_HEADER + 16) = 0;
		publish_barrier();
		*(volatile UINT16 *)(p + 14) = 1;
	}

	/* Match the Linux negotiated intersection, then mirror RESTART_DONE. */
	*(volatile UINT32 *)(p + 4) = 1U | (features << 8);
	flags = ro.flags & ~SMP2P_RESTART_ACK;
	if (ri.flags & SMP2P_RESTART_DONE)
		flags |= SMP2P_RESTART_ACK;
	*(volatile UINT32 *)(p + 16) = flags;
	publish_barrier();
	return NULL;
}

void smp2p_prepare(const void *dtb)
{
	int rmem, node;
	UINT32 addr, size, local, remote, item, outbound;

	smem = (struct smem_view){ 0 };
	adsp_doorbell = NULL;
	adsp_gcd_mapping = FALSE;
	if (!dtb || fdt_node_check_compatible(dtb, 0, "dell,latitude-7455") ||
	    fdt_node_check_compatible(dtb, 0, "qcom,x1e80100"))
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

		if (remote == 2 && item == 443 && outbound == 429) {
			adsp_ack_prepare(dtb, node);
			return;
		}
	}
}

/* Poll only after PAS has successfully started the full ADSP. A READY
 * sample may still belong to the lite image until we see it clear.
 */
void smp2p_adsp_handover(void)
{
	BOOLEAN sent = FALSE, cleared = FALSE;
	struct smem_view in, out;
	struct smp2p_state state;
	const char *reason = "missing ADSP mailbox";

	if (!adsp_doorbell)
		return;

	for (UINTN elapsed = 0; ; elapsed += POLL_MS) {
		if (!EFI_ERROR(find_item(smem, 2, 443, &in)) &&
		    !EFI_ERROR(read_mailbox_state(in, 2, FALSE, &state))) {
			if (!(state.value & SMP2P_READY))
				cleared = TRUE;
			if (cleared && (state.value & (SMP2P_READY | SMP2P_HANDOVER |
						       SMP2P_FATAL | SMP2P_STOP)) ==
				       (SMP2P_READY | SMP2P_HANDOVER))
				return;
			if (!sent && cleared && !EFI_ERROR(find_item(smem, 2, 429, &out))) {
				reason = adsp_publish_ack(in, out, adsp_gcd_mapping);
				if (!reason) {
					*adsp_doorbell = (IPCC_LPASS << 16) | IPCC_SMP2P;
					publish_barrier();
					sent = TRUE;
				}
			}
		}
		if (elapsed >= TIMEOUT_MS || EFI_ERROR(BS->Stall(POLL_MS * 1000)))
			break;
	}
	Print(u"qebspil: ADSP handover incomplete: %a\n",
	      sent ? "ACK sent" : !cleared ? "no READY transition" : reason);
}
