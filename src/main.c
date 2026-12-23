// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 Stephan Gerhold <stephan@gerhold.net>
 */

#include <efi.h>
#include <efilib.h>

#include "qebspil.h"

EFI_LOADED_IMAGE_PROTOCOL *LoadedImage;
static EFI_EVENT ebs_event;

static EFI_STATUS efi_late_ebs(void)
{
	EFI_STATUS status;

	status = pil_finish_all();
	/* X1E diagnostics include their own bounded wait and capture pause. */
	if (smp2p_wait_for_remotes())
		return status == EFI_NOT_FOUND ? EFI_SUCCESS : status;
	if (status == EFI_NOT_FOUND)
		return EFI_SUCCESS; /* No remoteprocs started */
	if (EFI_ERROR(status))
		return status;

	/*
	 * Wait a bit to let remoteprocs finish handover after startup.
	 * Stall() takes microseconds, not nanoseconds.
	 * Fallback for non-X1E platforms or disabled diagnostics.
	 */
	Print(u"qebspil: Waiting 500 ms for DSP handover\n");
	status = BS->Stall(500 * 1000);
	Print(u"qebspil: Handover delay completed: %r\n", status);
	return status;
}

static EFI_STATUS efi_dtb_changed(void)
{
	EFI_STATUS status;
	void *dtb;

	/* Free what we prepared last time in case the DTB changed */
	pil_free_all();
	smp2p_prepare(NULL);

	status = LibGetSystemConfigurationTable(&EfiDtbTableGuid, &dtb);
	if (status == EFI_NOT_FOUND)
		return EFI_SUCCESS; /* DTB was removed */
	if (EFI_ERROR(status))
		return status;

	status = dtb_enumerate_rprocs(dtb);
	if (status == EFI_NOT_FOUND)
		return EFI_SUCCESS; /* No remoteprocs found */
	if (EFI_ERROR(status))
		return status;

	smp2p_prepare(dtb);

	/* Register late EBS event (if not already) to start the rprocs later */
	if (!ebs_event) {
		status = event_register_late_ebs_callback(&ebs_event, efi_late_ebs);
		if (EFI_ERROR(status))
			return status;
	}

	return EFI_SUCCESS;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system_table)
{
	EFI_STATUS status;
	EFI_EVENT event;

	InitializeLib(image, system_table);

	Print(u"Hello World!\n");

	status = BS->HandleProtocol(image, &LoadedImageProtocol, (VOID**)&LoadedImage);
	if (EFI_ERROR(status))
		return status;

	status = scm_init();
	if (EFI_ERROR(status))
		return status;

	status = event_register_group_callback(&EfiDtbTableGuid, &event, efi_dtb_changed);
	if (EFI_ERROR(status))
		return status;

	return efi_dtb_changed();
}
