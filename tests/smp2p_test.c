// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define QEBSPIL_HOST_TEST 1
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

/* Represent actual hamoa.dtsi nodes: 1=reserved-memory, 2=smem,
 * 3=ADSP SMP2P, 4=CDSP SMP2P, 5=IPCC. */
int fdt_path_offset(const void *p, const char *s) {(void)p;return !strcmp(s,"/reserved-memory")?1:-1;}
int fdt_first_subnode(const void *p, int n) {(void)p;return n==1?2:-1;}
int fdt_next_subnode(const void *p, int n) {(void)p;(void)n;return -1;}
int fdt_node_check_compatible(const void *p, int n, const char *s) {
	(void)p;
	if (!n && p==(const void *)2) return -1;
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
	struct smem_view v;
	EFI_STATUS got=find_item(view,pid,item,&v);
	if (!EFI_ERROR(got)) got=read_mailbox_state(v,pid,FALSE,&s);
	assert(got==expected);
	if (!EFI_ERROR(got)) assert(s.value==val);
	test_count++;
}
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
	assert((UINTN)adsp_doorbell==0x40800c); test_count++;
	smp2p_prepare((const void *)2);
	assert(!adsp_doorbell && !smem.base); test_count++;
	mmio.Attribute=EFI_MEMORY_RO;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
	mmio.Attribute=0; mmio.Type=0;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
	mmio.Type=EfiMemoryMappedIO; mmio.PhysicalStart=0x40a000;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
	gcd_available=TRUE;
	gcd=(struct gcd_descriptor){.base=0x408000,.length=0x1000,.type=GCD_MEMORY_MAPPED_IO};
	assert(!ipcc_gcd_error(0x408000,0x1000)); test_count++;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
	gcd.type=0;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
	gcd.type=GCD_MEMORY_MAPPED_IO; gcd.attributes=EFI_MEMORY_RO;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;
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
	assert(!adsp_doorbell); test_count++;
	mmio.Attribute=0;
	gcd_available=FALSE;
	mmio.PhysicalStart=0x408000; mmio.VirtualStart=0x508000;
	smp2p_prepare((const void *)1);
	assert(!adsp_doorbell); test_count++;

	/* Acknowledge a restart and wait for fresh READY and HANDOVER. */
	init(12); in=uncached(0,0x10000,0,2,443,2,0);
	out=in+344+16;
	w16(out-16,0xa5a5); w16(out-14,429); w32(out-12,344); w16(out-8,4);
	w32(buf+0x10000+12,32+2*(16+344));
	init_ack_items(in,out);
	smem=view; adsp_doorbell=&doorbell;
	stalled=0; raise_ready=in+36; smp2p_adsp_handover();
	assert(doorbell==0x30002 && read32(out+16)==2 && stalled==100000); test_count++;
	doorbell=0; stalled=0; raise_ready=NULL; smp2p_adsp_handover();
	assert(!doorbell && stalled==TIMEOUT_MS*1000); test_count++;
	smp2p_prepare(NULL);
}

int main(void) {
	UINT8 *p,*q,*e;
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
	test_adsp_ack();
	(void)q;
	printf("%u host tests passed\n",test_count);
	return 0;
}
