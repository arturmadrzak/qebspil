// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "src/qebspil.h"
void smp2p_adsp_handover(void) {}
void Print(const char16_t *f, ...) {(void)f;}
BOOLEAN IsZeroGuid(const EFI_GUID *g) {static const EFI_GUID zero; return !memcmp(g,&zero,sizeof(zero));}
EFI_STATUS LibLocateProtocol(EFI_GUID *guid, VOID **protocol);
#define ZeroMem(ptr, size) memset((ptr), 0, (size))
#include "src/pil.c"
static char trace[1024];
static const char *failure;
static EFI_STATUS record(const char *op, unsigned id)
{
	char entry[40];
	int n = snprintf(entry, sizeof(entry), "%s%u", op, id);
	assert(n >= 0 && (size_t)n < sizeof(entry));
	assert(strlen(trace) + strlen(entry) + 2 < sizeof(trace));
	if (*trace) strcat(trace, " ");
	strcat(trace, entry);
	return failure && !strcmp(entry, failure) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
EFI_STATUS fw_check(const struct pil_fw *fw) { return record("check", fw->mem_addr); }
EFI_STATUS fw_load_metadata(struct pil_fw *fw) { return record("meta", fw->mem_addr); }
EFI_STATUS fw_load(const struct pil_fw *fw) { return record("load", fw->mem_addr); }
void fw_free(struct pil_fw *fw) { (void)fw; }
EFI_STATUS scm_pil_init(UINT8 id, EFI_PHYSICAL_ADDRESS m) { assert(id == m); return record("init", id); }
EFI_STATUS scm_pil_mem_setup(UINT8 id, EFI_PHYSICAL_ADDRESS addr, UINTN size) { assert(id == addr); (void)size; return record("mem", id); }
EFI_STATUS scm_pil_start(UINT8 id) { return record("start", id); }
EFI_STATUS scm_pil_stop(UINT8 id) { return record("stop", id); }

static const struct pil_type adsp = {
	.compatible = "qcom,x1e80100-adsp-pas",
	.id[PIL_DTB] = { .full = 36, .lite = 41 },
	.id[PIL_MAIN] = { .full = 1, .lite = 31 },
};
static const struct pil_type cdsp = {
	.compatible = "qcom,x1e80100-cdsp-pas",
	.id[PIL_DTB] = { .full = 37 },
	.id[PIL_MAIN] = { .full = 18 },
};
static const struct pil_type single = {
	.compatible = "qcom,sc7180-adsp-pas",
	.id[PIL_MAIN] = { .full = 1 },
};
static void test(const char *name, const struct pil_type *type, const char *fail,
		 EFI_STATUS expected_status, const char *expected)
{
	struct pil pil = { .type = type };
	trace[0] = 0;
	failure = fail;
	for (int c = 0; c < PIL_COMPONENTS; c++) {
		pil.fw[c].mem_addr = type->id[c].full;
		pil.fw[c].metadata = type->id[c].full;
	}
	EFI_STATUS status = pil_finish(&pil);
	if (status != expected_status || strcmp(trace, expected)) {
		fprintf(stderr, "%s: FAIL\nexpected: %s\nactual:   %s\n", name, expected, trace);
		assert(0);
	}
	printf("%s: PASS\n", name);
}
static const EFI_GUID adsp_main_guid = PIL_PROXY_ADSP_GUID;
static const EFI_GUID adsp_dtb_guid = PIL_PROXY_ADSP_DTB_GUID;
static const EFI_GUID cdsp_dtb_guid = PIL_PROXY_CDSP_DTB_GUID;
static EFI_GUID lookups[2];
static unsigned lookup_count, vote_count;
static const EFI_GUID *lookup_failure, *vote_failure;
static EFI_GUID active_guid;

static EFI_STATUS mock_vote(UINT32 mode)
{
	assert(mode == PIL_PROXY_MODE_VOTE);
	vote_count++;
	return vote_failure && !memcmp(&active_guid, vote_failure, sizeof(active_guid))
	       ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
static PIL_PROXY_PROTOCOL proxy = { .Revision = PIL_PROXY_REVISION, .Vote = mock_vote };
EFI_STATUS LibLocateProtocol(EFI_GUID *guid, VOID **protocol)
{
	assert(lookup_count < ARRAY_SIZE(lookups));
	lookups[lookup_count++] = *guid;
	if (lookup_failure && !memcmp(guid, lookup_failure, sizeof(*guid)))
		return EFI_NOT_FOUND;
	active_guid = *guid;
	*protocol = &proxy;
	return EFI_SUCCESS;
}
static void test_prepare(const char *name, const char *compat, const EFI_GUID *fail_lookup,
			 const EFI_GUID *fail_vote, bool missing_fw, EFI_STATUS expected,
			 unsigned expected_votes, const EFI_GUID *first, const EFI_GUID *second)
{
	struct pil pil = { .type = pil_types_find(compat) };
	assert(pil.type);
	lookup_count = vote_count = 0;
	lookup_failure = fail_lookup;
	vote_failure = fail_vote;
	for (int c = 0; c < PIL_COMPONENTS; c++)
		pil.fw[c].elf_data = missing_fw ? NULL : &pil;
	assert(pil_prepare(&pil) == expected);
	assert(lookup_count == (unsigned)(!!first + !!second));
	assert(vote_count == expected_votes);
	if (first)
		assert(!memcmp(&lookups[0], first, sizeof(*first)));
	if (second)
		assert(!memcmp(&lookups[1], second, sizeof(*second)));
	printf("%s: PASS\n", name);
}
int main(void)
{
	const char *adsp_ok = "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36 init1 mem1 load1 start1";
	test("ADSP sequential DTB then main startup", &adsp, NULL, EFI_SUCCESS, adsp_ok);
	test("CDSP original order", &cdsp, NULL, EFI_SUCCESS, "check37 check18 meta37 meta18 init37 mem37 init18 mem18 load37 load18 start37 start18");
	test("single-component DSP original order", &single, NULL, EFI_SUCCESS, "check1 meta1 init1 mem1 load1 start1");
	test("invalid firmware leaves lite untouched", &adsp, "check1", EFI_DEVICE_ERROR, "check36 check1");
	test("metadata failure leaves lite untouched", &adsp, "meta1", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1");
	test("first lite stop failure retains prior behavior", &adsp, "stop31", EFI_SUCCESS, adsp_ok);
	test("second lite stop failure retains prior behavior", &adsp, "stop41", EFI_SUCCESS, adsp_ok);
	test("main start failure rolls back DTB", &adsp, "start1", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36 init1 mem1 load1 start1 stop36");
	test("DTB init failure stops no full component", &adsp, "init36", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36");
	test("DTB memory setup failure", &adsp, "mem36", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36");
	test("DTB load failure", &adsp, "load36", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36");
	test("DTB start failure blocks main init", &adsp, "start36", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36");
	test("main init failure rolls back DTB", &adsp, "init1", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36 init1 stop36");
	test("main memory setup failure rolls back DTB", &adsp, "mem1", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36 init1 mem1 stop36");
	test("main load failure rolls back DTB", &adsp, "load1", EFI_DEVICE_ERROR, "check36 check1 meta36 meta1 stop31 stop41 init36 mem36 load36 start36 init1 mem1 load1 stop36");
	test("CDSP start failure original rollback", &cdsp, "start18", EFI_DEVICE_ERROR, "check37 check18 meta37 meta18 init37 mem37 init18 mem18 load37 load18 start37 start18 stop37");
	test("CDSP load failure original behavior", &cdsp, "load18", EFI_DEVICE_ERROR, "check37 check18 meta37 meta18 init37 mem37 init18 mem18 load37 load18");
	const char *x1_adsp = "qcom,x1e80100-adsp-pas";
	test_prepare("ADSP DTB then main proxy votes", x1_adsp, NULL, NULL, false,
		     EFI_SUCCESS, 2, &adsp_dtb_guid, &adsp_main_guid);
	test_prepare("ADSP missing main proxy is nonfatal", x1_adsp, &adsp_main_guid, NULL, false,
		     EFI_SUCCESS, 1, &adsp_dtb_guid, &adsp_main_guid);
	test_prepare("ADSP main vote failure is nonfatal", x1_adsp, NULL, &adsp_main_guid, false,
		     EFI_SUCCESS, 2, &adsp_dtb_guid, &adsp_main_guid);
	test_prepare("ADSP missing primary proxy aborts", x1_adsp, &adsp_dtb_guid, NULL, false,
		     EFI_NOT_FOUND, 0, &adsp_dtb_guid, NULL);
	test_prepare("ADSP primary vote failure aborts", x1_adsp, NULL, &adsp_dtb_guid, false,
		     EFI_DEVICE_ERROR, 1, &adsp_dtb_guid, NULL);
	test_prepare("ADSP missing firmware aborts before voting", x1_adsp, NULL, NULL, true,
		     EFI_LOAD_ERROR, 0, NULL, NULL);
	test_prepare("CDSP still only votes DTB", "qcom,x1e80100-cdsp-pas", NULL, NULL, false,
		     EFI_SUCCESS, 1, &cdsp_dtb_guid, NULL);
	test_prepare("SC8280XP still only votes main", "qcom,sc8280xp-adsp-pas", NULL, NULL, false,
		     EFI_SUCCESS, 1, &adsp_main_guid, NULL);
	test_prepare("SC7180 still does not vote", "qcom,sc7180-adsp-pas", NULL, NULL, false,
		     EFI_SUCCESS, 0, NULL, NULL);
	return 0;
}
