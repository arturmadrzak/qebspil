// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "src/smp2p.c"
static UINT32 mem[0x200000/4];
static UINT8 *buf = (UINT8 *)mem;
static struct smem_view view = { (UINT8 *)mem, sizeof(mem) };
static unsigned long stalled;
static UINT8 *raise_ready;
static unsigned int test_count;
void Print(const char16_t *fmt, ...) {(void)fmt;}
static void w16(UINT8 *p, UINT32 v) {p[0] = v; p[1] = v >> 8;}
static void w32(UINT8 *p, UINT32 v) {w16(p,v); w16(p+2,v>>16);}
static EFI_STATUS stall(UINTN us) {
	stalled += us;
	if (raise_ready && stalled >= 100000) w32(raise_ready, 6);
	return EFI_SUCCESS;
}
static EFI_BOOT_SERVICES bs = {.Stall = stall};
EFI_BOOT_SERVICES *BS = &bs;
#if QEBSPIL_ADSP_SSR_ACK
static EFI_MEMORY_DESCRIPTOR mmio;
static struct gcd_descriptor gcd;
static BOOLEAN gcd_available;
static EFI_STATUS gcd_status;
static EFI_STATUS get_gcd(EFI_PHYSICAL_ADDRESS addr, struct gcd_descriptor *d) {
	assert(addr==0x408000); *d=gcd; return gcd_status;
}
static struct dxe_services_prefix dxe={
	.header={.Signature=DXE_SERVICES_SIGNATURE,.HeaderSize=sizeof(struct dxe_services_prefix)},
	.get_memory_space_descriptor=get_gcd,
};
EFI_STATUS LibGetSystemConfigurationTable(EFI_GUID *guid, VOID **data) {
	assert(!memcmp(guid,&dxe_services_guid,sizeof(*guid)));
	*data=gcd_available?&dxe:NULL;
	return gcd_available?EFI_SUCCESS:EFI_NOT_FOUND;
}
EFI_MEMORY_DESCRIPTOR *LibMemoryMap(UINTN *count, UINTN *key, UINTN *stride, UINT32 *version) {
	EFI_MEMORY_DESCRIPTOR *p = malloc(sizeof(*p));
	assert(p); *p=mmio; *count=1; *key=0; *stride=sizeof(*p); *version=1;
	return p;
}
void FreePool(void *p) { free(p); }
#endif

/* Represent actual hamoa.dtsi nodes: 1=reserved-memory, 2=smem,
 * 3=ADSP SMP2P, 4=CDSP SMP2P, 5=IPCC. */
int fdt_path_offset(const void *p, const char *s) {(void)p;return !strcmp(s,"/reserved-memory")?1:-1;}
int fdt_first_subnode(const void *p, int n) {(void)p;return n==1?2:-1;}
int fdt_next_subnode(const void *p, int n) {(void)p;(void)n;return -1;}
int fdt_node_check_compatible(const void *p, int n, const char *s) {
	(void)p;
	if (n==0) return strcmp(s,"dell,latitude-7455") && strcmp(s,"qcom,x1e80100");
	return n==2 ? strcmp(s,"qcom,smem") : n==3||n==4 ? strcmp(s,"qcom,smp2p") :
		n==5 ? strcmp(s,"qcom,x1e80100-ipcc") : -1;
}
int fdt_next_node(const void *p, int n, int *d) {(void)p;(void)d;return n<5?n+1:-1;}
bool lkfdt_node_is_available(const void *p, int n) {(void)p;return n>=1&&n<=5;}
int lkfdt_get_reg(const void *p,int x,int y,uint32_t *a,uint32_t *s) {
	(void)p;
	if(x==6&&y==5){*a=0x408000;*s=0x1000;return 0;}
	if(x!=1||y!=2)return -1;
	*a=0xffe00000;*s=0x200000;return 0;
}
int lkfdt_getprop_u32(const void *p,int n,const char *s,uint32_t *v) {
	(void)p;
	if(n==5&&!strcmp(s,"#mbox-cells")){*v=2;return 0;}
	if(n!=3&&n!=4)return -1;
	if(!strcmp(s,"qcom,local-pid")){*v=0;return 0;}
	if(!strcmp(s,"qcom,remote-pid")){*v=n==3?2:5;return 0;}
	return -1;
}
int lkfdt_u32list_get(const void *p,int n,const char *s,int i,uint32_t *v) {
	static const uint32_t ids[2][2]={{443,429},{94,432}};
	static const uint32_t mboxes[]={42,3,2};
	(void)p;
	if(n==3&&!strcmp(s,"mboxes")&&i>=0&&i<3){*v=mboxes[i];return 0;}
	if(n<3||n>4||i<0||i>1||strcmp(s,"qcom,smem"))return -1;
	*v=ids[n-3][i];return 0;
}

int fdt_node_offset_by_phandle(const void *p, uint32_t ph) {(void)p;return ph==42?5:-1;}
int fdt_parent_offset(const void *p, int n) {(void)p;return n==5?6:-1;}

/* Independently check the SMEM offsets using the kernel struct layout. */
struct proc_comm { uint32_t command,status,params[2]; };
struct global_entry { uint32_t allocated,offset,size,aux_base; };
struct smem_header {
	struct proc_comm proc_comm[4];
	uint32_t version[32],initialized,free_offset,available,reserved;
	struct global_entry toc[512];
};
_Static_assert(offsetof(struct smem_header, version[7])==92,"version");
_Static_assert(offsetof(struct smem_header, initialized)==192,"initialized");
_Static_assert(offsetof(struct smem_header, reserved)==204,"reserved");
_Static_assert(offsetof(struct smem_header, toc)==208,"toc");

static void init(unsigned int version) {
	memset(mem, 0, sizeof(mem));
	w32(buf+192, 1);
	w32(buf+92, version <<16);
}
static UINT8 *toc_entry(unsigned n,unsigned off,unsigned len,unsigned h0,unsigned h1) {
	UINT8 *toc = buf+sizeof(mem)-4096;
	w32(toc,0x434f5424); w32(toc+4,1); w32(toc+8,n+1);
	UINT8 *e = toc+32+n*48;
	w32(e,off); w32(e+4,len); w16(e+12,h0); w16(e+14,h1); w32(e+16,64);
	UINT8 *p=buf+off;
	w32(p,0x54525024); w16(p+4,h0); w16(p+6,h1); w32(p+8,len);
	w32(p+12,32); w32(p+16,len);
	return p;
}
static void item_init(UINT8 *p,unsigned item,unsigned pid,unsigned value) {
	w32(p,SMP2P_MAGIC); p[4]=2; w16(p+8,pid); w16(p+10,0);
	w16(p+12,16); w16(p+14,1); memcpy(p+20,"slave-kernel",13);
	w32(p+36,value);
	(void)item;
}
static UINT8 *uncached(unsigned int n,unsigned int off,unsigned h0,unsigned h1,unsigned item,unsigned pid,unsigned value) {
	UINT8 *p=toc_entry(n,off,0x1000,h0,h1);
	UINT8 *h=p+32; w16(h,0xa5a5); w16(h+2,item); w32(h+4,344); w16(h+8,4);
	w32(p+12,32+16+344);
	item_init(h+16,item,pid,value);
	return h+16;
}
static UINT8 *cached(unsigned int off,unsigned item,unsigned pid,unsigned value) {
	UINT8 *p=toc_entry(0,off,0x1000,0,pid);
	UINT8 *h=p+0x1000-64; w16(h,0xa5a5); w16(h+2,item); w32(h+4,384); w16(h+8,44);
	w32(p+16,0x1000-64-384);
	item_init(h-384,item,pid,value);
	return h-384;
}
static void check(unsigned pid,unsigned item,EFI_STATUS expected,unsigned val) {
	struct smp2p_state s={0};
	EFI_STATUS got=read_state(view,pid,item,&s);
	assert(got==expected);
	if (!EFI_ERROR(got)) assert(s.value==val);
	test_count++;
}
#if QEBSPIL_ADSP_SSR_ACK
static void init_ack_items(UINT8 *in, UINT8 *out) {
	memset(in,0,340); memset(out,0,340);
	item_init(in,443,2,0);
	w32(in+4,0x101); w32(in+16,1);
	w32(out,SMP2P_MAGIC); w32(out+4,0x101);
	w16(out+8,0); w16(out+10,2); w16(out+12,16);
}

static void test_adsp_ack(void) {
	UINT32 a[85],b[85],before[85],snapshot[85],doorbell=0;
	UINT8 *in=(UINT8 *)a,*out=(UINT8 *)b;
	struct smem_view iv={in,sizeof(a)}, ov={out,sizeof(b)};
	struct smp2p_state state;
	struct dsp_diag dsp={.pid=2,.item=443,.outbound_item=429,.started=TRUE,.seen_clear=TRUE};
	const char *detail;

	init_ack_items(in,out);
	memcpy(before,a,sizeof(a)); memcpy(snapshot,b,sizeof(b));
	assert(adsp_publish_ack(iv,ov,TRUE)); /* host cannot validate stage-1 translation */
	assert(!memcmp(a,before,sizeof(a)) && !memcmp(b,snapshot,sizeof(b)));
	test_count++;
	assert(!adsp_publish_ack(iv,ov,FALSE));
	assert(read_mailbox_state(ov,2,TRUE,&state)==EFI_SUCCESS);
	assert(state.value==0&&state.entries==1&&state.flags==2&&state.features==1);
	assert(!memcmp(a,before,sizeof(a)));
	test_count++;
	memcpy(snapshot,b,sizeof(b));
	assert(adsp_publish_ack(iv,ov,FALSE)); assert(!memcmp(b,snapshot,sizeof(b)));
	test_count++;
	/* Exercise no-write conditions with an otherwise valid pending ACK. */
	for (unsigned int i=0;i<10;i++) {
		init_ack_items(in,out);
		struct smem_view v=ov;
		switch(i) {
		case 0: w32(in+4,1); break;
		case 1: out[4]=2; break;
		case 2: w32(in+36,2); break;
		case 3: w32(in+36,1); break;
		case 4: w32(in+36,8); break;
		case 5: w16(out+10,5); break;
		case 6: w16(out+12,0); break;
		case 7: v.size=40; break;
		case 8: w16(out+14,1); memcpy(out+20,"master-kernel",14); w32(out+36,4); break;
		case 9: v=iv; break;
		}
		memcpy(snapshot,b,sizeof(b)); memcpy(before,a,sizeof(a));
		detail=adsp_publish_ack(iv,v,FALSE);
		assert(detail && !memcmp(b,snapshot,sizeof(b)) && !memcmp(a,before,sizeof(a)));
		test_count++;
	}
	init_ack_items(in,out);
	w16(out+14,1); memcpy(out+20,"master-kernel",14);
	w32(out+16,0x80);
	assert(!adsp_publish_ack(iv,ov,FALSE)); assert(read32(out+16)==0x82);
	test_count++;

	/* Arm only on a matching, writable MMIO descriptor. */
	mmio=(EFI_MEMORY_DESCRIPTOR){.Type=EfiMemoryMappedIO,.PhysicalStart=0x408000,.NumberOfPages=1};
	smp2p_prepare((const void *)1);
	assert((UINTN)adsp_doorbell==0x40800c && !adsp_arm_detail); test_count++;
	mmio.Attribute=EFI_MEMORY_RO;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC EFI MMIO is access-protected")); test_count++;
	mmio.Attribute=0; mmio.Type=0;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC range is not EFI MMIO")); test_count++;
	mmio.Type=EfiMemoryMappedIO; mmio.PhysicalStart=0x40a000;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"DXE GCD service unavailable")); test_count++;
	gcd_available=TRUE;
	gcd=(struct gcd_descriptor){.base=0x408000,.length=0x1000,.type=GCD_MEMORY_MAPPED_IO};
	assert(!ipcc_gcd_error(0x408000,0x1000)); test_count++;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"ARM64 write-translation probe unavailable")); test_count++;
	gcd.type=0;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC GCD range not MMIO")); test_count++;
	gcd.type=GCD_MEMORY_MAPPED_IO; gcd.attributes=EFI_MEMORY_RO;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC GCD MMIO access-protected")); test_count++;
	gcd.attributes=0; gcd.length=0x800;
	assert(!strcmp(ipcc_gcd_error(0x408000,0x1000),"IPCC GCD range incomplete")); test_count++;
	gcd.length=0x1000; dxe.header.Signature=0;
	assert(!strcmp(ipcc_gcd_error(0x408000,0x1000),"invalid DXE services table")); test_count++;
	dxe.header.Signature=DXE_SERVICES_SIGNATURE;
	gcd_status=EFI_NOT_FOUND;
	assert(!strcmp(ipcc_gcd_error(0x408000,0x1000),"IPCC missing in DXE GCD map")); test_count++;
	gcd_status=EFI_SUCCESS;
	/* PAR decode: reject translation failures, nonidentity and Normal memory. */
	assert(!ipcc_par_error(0x0400000000408800ULL,0x40800c));
	assert(ipcc_par_error(1,0x40800c));
	assert(ipcc_par_error(0x0400000000508800ULL,0x40800c));
	assert(ipcc_par_error(0x4400000000408800ULL,0x40800c));
	test_count++;
	/* Do not use a valid GCD descriptor to override a protected EFI map. */
	mmio.PhysicalStart=0x408000; mmio.Attribute=EFI_MEMORY_RO;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC EFI MMIO is access-protected")); test_count++;
	mmio.Attribute=0;
	gcd_available=FALSE;
	mmio.PhysicalStart=0x408000; mmio.VirtualStart=0x508000;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell && !strcmp(adsp_ack_result(),"IPCC EFI MMIO is not identity mapped")); test_count++;

	/* Full item lookup and one doorbell only; CDSP/wrong item untouched. */
	init(12); in=uncached(0,0x10000,0,2,443,2,0);
	out=in+344+16;
	w16(out-16,0xa5a5); w16(out-14,429); w32(out-12,344); w16(out-8,4);
	w32(buf+0x10000+12,32+2*(16+344));
	init_ack_items(in,out);
	smem=view; adsp_doorbell=&doorbell;
	dsp.pid=5; try_adsp_ack(&dsp); assert(!doorbell);
	dsp.pid=2; dsp.item=94; try_adsp_ack(&dsp); assert(!doorbell);
	dsp.item=443; try_adsp_ack(&dsp);
	assert(adsp_ack_sent && doorbell==0x30002 && read32(out+16)==2);
	assert(!strcmp(adsp_ack_result(),"ACK sent"));
	doorbell=0; try_adsp_ack(&dsp); assert(!doorbell);
	test_count++;
	smp2p_prepare(NULL);
}
#endif

int main(void) {
	UINT8 *p,*q,*e;
	struct pil_type adsp={.compatible="qcom,x1e80100-adsp-pas"};
	struct pil a={.type=&adsp};
	struct smp2p_state state;
	char reason[CRASH_REASON_LEN + 1];
	BOOLEAN truncated;
	/* This would fail against the original wrong index. */
	smp2p_prepare((const void *)1);
	assert(dsps[0].configured && dsps[0].item==443 && dsps[0].outbound_item==429);
	assert(dsps[1].configured && dsps[1].item==94 && dsps[1].outbound_item==432);
	assert(smem.size==0x200000 && (uintptr_t)smem.base==0xffe00000);
	test_count++;
	init(12); p=uncached(0,0x10000,0,2,443,2,6); q=uncached(1,0x12000,5,0,94,5,6);
	check(2,443,EFI_SUCCESS,6); check(5,94,EFI_SUCCESS,6); check(2,94,EFI_NOT_FOUND,0);
	w32(p+36,0); check(2,443,EFI_SUCCESS,0); w32(p,0x504d5320); check(2,443,EFI_VOLUME_CORRUPTED,0);
	w32(p,SMP2P_MAGIC); w16(p+14,17); check(2,443,EFI_VOLUME_CORRUPTED,0);
	w16(p+14,1); w16(p+8,5); check(2,443,EFI_VOLUME_CORRUPTED,0);
	w16(p+8,2); w32(p-12,0xffffffff); check(2,443,EFI_VOLUME_CORRUPTED,0);
	init(12); p=cached(0x10000,443,2,6); check(2,443,EFI_SUCCESS,6);
	init(12); p=uncached(0,0x10000,0xfffe,0xfffe,443,2,6); check(2,443,EFI_SUCCESS,6);
	init(11); e=buf+SMEM_GLOBAL_TOC+443*16; w32(e,1);w32(e+4,0x10000);w32(e+8,340);
	item_init(buf+0x10000,443,2,6); check(2,443,EFI_SUCCESS,6);
	w32(e+4,0xfffffff0); check(2,443,EFI_VOLUME_CORRUPTED,0);
	init(12); p=uncached(0,0x10000,0,2,443,2,6);
	w32(buf+sizeof(mem)-4096+8,10000); check(2,443,EFI_VOLUME_CORRUPTED,0);
	init(12); p=uncached(0,0x10000,0,2,443,2,6);
	w32(p-12,16); check(2,443,EFI_VOLUME_CORRUPTED,0);
	init(12); p=uncached(0,0x10000,0,2,443,2,6);
	w32(p-16,0); check(2,443,EFI_VOLUME_CORRUPTED,0);
	init(12); p=uncached(0,0x10000,0,2,443,2,6);
	/* A high old READY bit must not count as a fresh full start. */
	smp2p_prepare(NULL); smem=view; dsps[0].configured=1; dsps[0].item=443;
	smp2p_before_start(&a); smp2p_after_lite_stop(&a); smp2p_after_start(&a,EFI_SUCCESS);
	assert(!ready(&dsps[0])); stalled=0; assert(smp2p_wait_for_remotes());
	assert(stalled==20000000 && !ready(&dsps[0])); test_count++;
	/* Observable clear then ready + handover, early exit plus capture. */
	smp2p_prepare(NULL); smem=view; dsps[0].configured=1; dsps[0].item=443;
	smp2p_before_start(&a); w32(p+36,0); smp2p_after_lite_stop(&a);
	smp2p_after_start(&a,EFI_SUCCESS); raise_ready=p+36; stalled=0;
	assert(smp2p_wait_for_remotes()); assert(stalled==10100000 && ready(&dsps[0])); test_count++;
	raise_ready=NULL; w32(p+36,7); sample(&dsps[0],"test",FALSE); assert(!ready(&dsps[0]));
	w32(p+36,14); sample(&dsps[0],"test",FALSE); assert(!ready(&dsps[0]));
	w32(p+36,2); sample(&dsps[0],"test",FALSE); assert(!ready(&dsps[0])); test_count++;
	/* AP-owned item has reverse PIDs and a master-kernel entry. */
	init(12); p=uncached(0,0x10000,0,2,429,2,0);
	w16(p+8,0); w16(p+10,2); memcpy(p+20,"master-kernel",14);
	assert(read_item_state(view,2,429,TRUE,&state)==EFI_SUCCESS);
	assert(state.sender==0 && state.receiver==2 && !state.value);
	assert(read_state(view,2,429,&state)==EFI_VOLUME_CORRUPTED);
	assert(!strcmp(state.detail,"magic/PID mismatch"));
	test_count++;
	p[4]=0; assert(read_item_state(view,2,429,TRUE,&state)==EFI_NOT_READY);
	assert(!strcmp(state.detail,"version zero")); test_count++;
	p[4]=2; w16(p+14,0);
	assert(read_item_state(view,2,429,TRUE,&state)==EFI_NOT_FOUND);
	assert(!strcmp(state.detail,"master-kernel absent")); test_count++;
	/* Linux does not require HANDOVER, but the stricter proof does. */
	dsps[0].last_status=EFI_SUCCESS; dsps[0].last.value=SMP2P_READY;
	assert(!strcmp(attach_state(&dsps[0]),"YES") && !ready(&dsps[0]));
	dsps[0].last.value=SMP2P_READY|SMP2P_FATAL;
	assert(!strcmp(attach_state(&dsps[0]),"NO (fatal/stop)"));
	dsps[0].last_status=EFI_NOT_FOUND;
	assert(!strcmp(attach_state(&dsps[0]),"UNKNOWN")); test_count++;
	/* Crash reasons use the global partition, even with private edges.
	 * CDSP item 601 is valid on v12, beyond the legacy global heap table. */
	init(12); p=uncached(0,0x10000,0xfffe,0xfffe,601,5,0);
	q=uncached(1,0x12000,0,5,601,5,0);
	memset(p,0,340); memcpy(p,"DSP error\n",10);
	assert(read_crash_reason(view,601,reason,&truncated)==EFI_SUCCESS);
	assert(!strcmp(reason,"DSP error?") && !truncated);
	memset(p,'X',340);
	assert(read_crash_reason(view,601,reason,&truncated)==EFI_SUCCESS);
	assert(strlen(reason)==CRASH_REASON_LEN && truncated);
	assert(read_crash_reason(view,423,reason,&truncated)==EFI_NOT_FOUND);
	test_count++;
	/* No target, no delay. */
	smp2p_prepare(NULL); stalled=0; assert(!smp2p_wait_for_remotes() && !stalled); test_count++;
#if QEBSPIL_ADSP_SSR_ACK
	test_adsp_ack();
#endif
	(void)q;
	printf("%u host tests passed\n",test_count);
	return 0;
}
