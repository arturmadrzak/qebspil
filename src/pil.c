// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Stephan Gerhold <stephan@gerhold.net>
 */

#include <efi.h>
#include <efilib.h>

#include "qebspil.h"
#include "external/pil-proxy-protocol.h"

#define MAX_PIL_NUM		4	/* SC8280XP */

static struct pil loaded_pil[MAX_PIL_NUM];

static const char *const pil_component_names[PIL_COMPONENTS] = {
	" DTB",
	"",
};

struct pil *pil_alloc(const struct pil_type *type)
{
	for (UINTN i = 0; i < ARRAY_SIZE(loaded_pil); i++) {
		if (loaded_pil[i].type) {
			if (loaded_pil[i].type == type)
				return NULL;
			continue;
		}

		loaded_pil[i].type = type;
		return &loaded_pil[i];
	}

	return NULL;
}

EFI_STATUS pil_proxy_vote(const EFI_GUID *guid)
{
	PIL_PROXY_PROTOCOL *proxy;
	EFI_STATUS status;

	if (!guid)
		return EFI_INVALID_PARAMETER;

	status = LibLocateProtocol((EFI_GUID*)guid, (VOID**)&proxy);
	if (EFI_ERROR(status))
		return status;

	return proxy->Vote(PIL_PROXY_MODE_VOTE);
}

EFI_STATUS pil_prepare(struct pil *pil)
{
	EFI_STATUS status;

	/* Make sure firmware was loaded for all components */
	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		if (!pil->fw[c].elf_data)
			return EFI_LOAD_ERROR;

		/*
		 * TODO: Perhaps we should parse the EFI memory map and ensure
		 * that the memory regions are reserved?
		 */
	}

	/*
	 * Ideally we'd make this vote right before we boot the remoteproc and
	 * drop it right after. Unfortunately since we run in EBS, the driver
	 * that provides us with the convenient proxy vote protocol will likely
	 * be shutting down so we can't really rely on it being available then.
	 *
	 * Thus we just vote early and hope the OS will drop the vote later.
	 */
	if (!IsZeroGuid(&pil->type->proxy_guid)) {
		status = pil_proxy_vote(&pil->type->proxy_guid);
		if (EFI_ERROR(status)) {
			Print(u"qebspil: Proxy vote failed for %a: %r\n",
			      pil->type->compatible, status);
			return status;
		}
		if (!IsZeroGuid(&pil->type->main_proxy_guid))
			Print(u"qebspil: Primary proxy vote for %a: %r\n",
			      pil->type->compatible, status);
	}

	/*
	 * X1 ADSP has a separate main-image proxy protocol. Request it
	 * alongside the existing DTB vote. Some firmware may not expose
	 * it, so report failures without making this extra vote mandatory.
	 */
	if (!IsZeroGuid(&pil->type->main_proxy_guid)) {
		status = pil_proxy_vote(&pil->type->main_proxy_guid);
		Print(u"qebspil: Main-image proxy vote for %a: %r\n",
		      pil->type->compatible, status);
	}

	/*
	 * We could move fw_check() and fw_load_metadata() here, but for now
	 * we just do it all together in pil_finish() below (on late EBS).
	 */

	return EFI_SUCCESS;
}

static EFI_STATUS pil_init_component(struct pil *pil, enum pil_component c)
{
	const struct pil_fw *fw = &pil->fw[c];
	EFI_STATUS status;

	status = scm_pil_init(pil->type->id[c].full, fw->metadata);
	if (EFI_ERROR(status)) {
		Print(u"qebspil: Failed to init firmware for %a%a: %r (wrong firmware?)\n",
		      pil->type->compatible, pil_component_names[c], status);
		return status;
	}

	status = scm_pil_mem_setup(pil->type->id[c].full, fw->mem_addr, fw->mem_size);
	if (EFI_ERROR(status))
		Print(u"qebspil: Failed to setup memory area for %a%a: %r\n",
		      pil->type->compatible, pil_component_names[c], status);

	return status;
}

static EFI_STATUS pil_load_component(struct pil *pil, enum pil_component c)
{
	EFI_STATUS status;

	status = fw_load(&pil->fw[c]);
	if (EFI_ERROR(status))
		Print(u"qebspil: Failed to load firmware for %a%a: %r\n",
		      pil->type->compatible, pil_component_names[c], status);

	return status;
}

static EFI_STATUS pil_start_component(struct pil *pil, enum pil_component c)
{
	EFI_STATUS status;

	status = scm_pil_start(pil->type->id[c].full);
	if (EFI_ERROR(status))
		Print(u"qebspil: Failed to authenticate and start firmware for %a%a: %r\n",
		      pil->type->compatible, pil_component_names[c], status);

	return status;
}

static void pil_rollback_started(struct pil *pil, enum pil_component before)
{
	for (enum pil_component b = before; b > 0; b--)
		if (pil_has_component(pil, b - 1))
			scm_pil_stop(pil->type->id[b - 1].full);
}

static EFI_STATUS pil_start_sequential(struct pil *pil)
{
	enum pil_component c;
	EFI_STATUS status;

	/*
	 * The Linux PAS driver completes DTB authentication before
	 * initializing the main image. Keep the two stages separate
	 * when replacing firmware started by the bootloader.
	 */
	Print(u"qebspil: Sequential startup for %a\n", pil->type->compatible);
	for (c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = pil_init_component(pil, c);
		if (EFI_ERROR(status))
			goto rollback;

		status = pil_load_component(pil, c);
		if (EFI_ERROR(status))
			goto rollback;

		status = pil_start_component(pil, c);
		if (EFI_ERROR(status))
			goto rollback;

		Print(u"qebspil: PAS %d authenticated and started for %a%a\n",
		      pil->type->id[c].full, pil->type->compatible, pil_component_names[c]);
	}

	return EFI_SUCCESS;

rollback:
	pil_rollback_started(pil, c);
	return status;
}

static EFI_STATUS pil_finish(struct pil *pil)
{
	EFI_STATUS status;
	BOOLEAN replace_lite = FALSE;

	Print(u"qebspil: Starting remoteproc: %a\n", pil->type->compatible);

	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = fw_check(&pil->fw[c]);
		if (EFI_ERROR(status)) {
			Print(u"qebspil: Firmware check failed for %a%a: %r\n",
			      pil->type->compatible, pil_component_names[c], status);
			return status;
		}
	}

	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = fw_load_metadata(&pil->fw[c]);
		if (EFI_ERROR(status)) {
			Print(u"qebspil: Failed to load firmware metadata for %a%a: %r\n",
			      pil->type->compatible, pil_component_names[c], status);
			return status;
		}
	}

	/*
	 * Stop the lite firmware before initializing the replacement images,
	 * as the Linux PAS driver does. All images have been checked and
	 * their metadata prepared, so only now disturb the running DSP.
	 * Stop the main component first, then the DTB.
	 */
	smp2p_before_start(pil);
	for (enum pil_component b = PIL_COMPONENTS; b > 0; b--) {
		UINT8 id = pil->type->id[b - 1].lite;

		if (!pil_has_component(pil, b - 1) || !id)
			continue;

		replace_lite = TRUE;
		status = scm_pil_stop(id);
		/* The lite firmware might not have been running. */
		Print(u"qebspil: Lite shutdown for %a%a (PAS %d): %r\n",
		      pil->type->compatible, pil_component_names[b - 1], id, status);
	}

	if (replace_lite) {
		smp2p_after_lite_stop(pil);
		return pil_start_sequential(pil);
	}

	/* Preserve the original ordering for processors without lite firmware. */
	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = pil_init_component(pil, c);
		if (EFI_ERROR(status))
			return status;
	}

	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = pil_load_component(pil, c);
		if (EFI_ERROR(status))
			return status;
	}

	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++) {
		if (!pil_has_component(pil, c))
			continue;

		status = pil_start_component(pil, c);
		if (EFI_ERROR(status)) {
			pil_rollback_started(pil, c);
			return status;
		}
	}

	return EFI_SUCCESS;
}

EFI_STATUS pil_finish_all(void)
{
	EFI_STATUS found = EFI_NOT_FOUND;
	EFI_STATUS status;

	for (UINTN i = 0; i < ARRAY_SIZE(loaded_pil); i++) {
		if (!loaded_pil[i].type)
			break;

		status = pil_finish(&loaded_pil[i]);
		smp2p_after_start(&loaded_pil[i], status);
		if (!EFI_ERROR(status))
			found = EFI_SUCCESS;
	}

	return found;
}

void pil_free(struct pil *pil)
{
	for (enum pil_component c = 0; c < PIL_COMPONENTS; c++)
		fw_free(&pil->fw[c]);
	ZeroMem(pil, sizeof(*pil));
}

void pil_free_all(void)
{
	for (UINTN i = 0; i < ARRAY_SIZE(loaded_pil); i++)
		pil_free(&loaded_pil[i]);
}
