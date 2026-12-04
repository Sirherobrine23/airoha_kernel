#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Register mailbox checks used by epon.py; MMIO completion is simulated."""


def section(text, start, end):
    return text[text.index(start):text.index(end, text.index(start))]


SHIM = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
#define BIT(n) (1UL<<(n))
#define GENMASK(h,l) (((uint32_t)-1>>(31-(h))) & ((uint32_t)-1<<(l)))
#define FIELD_GET(m,v) (((v)&(m))>>__builtin_ctz(m))
#define READ_ONCE(v) (v)
#define mutex_lock(p) ((void)(p))
#define mutex_unlock(p) ((void)(p))
#define EINVAL 22
#define EOPNOTSUPP 95
#define ENOLINK 67
#define EHOSTDOWN 112
#define XPON_TECH_EPON 2
#define XPON_TECH_XEPON 5
#define XPON_ENDPOINT_LLID 2
#define XPON_UAPI_CRYPTO_EPON_TRIPLE_CHURN 3
#define XPON_UAPI_CRYPTO_PENDING 1
#define XPON_UAPI_CRYPTO_DIR_DOWNSTREAM 1
struct airoha_xpon_match_data {bool has_10g,ieee_v2;};
struct xpon_link_mode {int tech;};
struct xpon_crypto_port_info {u16 port_id;u8 port_type,mode,status,direction,key_index;};
struct xpon_report_config {u8 queue,set,sets;u32 threshold_tq;};
struct airoha_xpon {
 const struct airoha_xpon_match_data *data;struct xpon_link_mode mode;
 bool started;struct {bool valid;} llid[32];int lock,epon_dba_lock;
 u32 regs[512],key_cmd[3],key_value[3];unsigned keys,reports;
};
struct xpon_device {struct airoha_xpon *priv;};
static struct airoha_xpon *xpon_device_priv(struct xpon_device *x) {return x->priv;}
static bool xpon_tech_is_ieee(int t) {return t==2||t==5;}
static bool is_xepon_mode(const struct xpon_link_mode *m) {return m->tech==5;}
static void xpon_report_port_crypto(struct xpon_device *x,const struct xpon_crypto_port_info *i) {assert(i->port_id==32||i->port_id==8);x->priv->reports++;}
#define read_poll_timeout(op,v,cond,a,b,c,...) ({(v)=op(__VA_ARGS__);(cond)?0:-110;})
'''

MMIO = r'''
static bool fail_key;
static u32 epon_rr(struct airoha_xpon *p,u32 off) {return p->regs[epon_reg_offset(p,off)/4];}
static void epon_wr(struct airoha_xpon *p,u32 off,u32 value) {
 p->regs[epon_reg_offset(p,off)/4]=value;
 if(off==EPON_SECURITY_KEY_CFG) {
  assert(p->keys<3);p->key_cmd[p->keys]=value;
  p->key_value[p->keys++]=epon_rr(p,EPON_SECURITY_KEY_DATA);
  if(!fail_key)p->regs[epon_reg_offset(p,off)/4]|=SEC_KEY_DONE;
 }
 if(off==EPON_RPT_QTHLD_CFG)p->regs[epon_reg_offset(p,off)/4]|=BIT(30);
}
'''

TESTS = r'''
int main(void) {
 const struct airoha_xpon_match_data variants[]={{},{true,false},{true,true}};
 const u8 key[]={1,2,3,4,5,6,7,8,9};
 for(unsigned v=0;v<3;v++)for(int tech=2;tech<=5;tech+=3) {
  if(!v&&tech==5)continue;
  struct airoha_xpon p={.data=&variants[v],.started=true,.mode.tech=tech};
  struct xpon_device x={&p};u16 id=v?32:8;p.llid[id-1].valid=true;
  assert(ieee_llid_count(&p)==id);
  assert(epon_llid_off(&p,id-1)==(v?0x484:0x48));
  assert(epon_reg_offset(&p,epon_llid_off(&p,id-1))==(v==2?0xfc:v?0x484:0x48));
  assert(epon_reg_offset(&p,EPON_LOCAL_TIME)==(v==2?0x6cc:0x80));
  size_t n=tech==5?9:3;
  assert(!airoha_mac_set_llid_key(&x,id,1,key,n));
  assert(p.keys==n/3&&p.reports==1);
  for(unsigned i=0;i<p.keys;i++) {
   assert(p.key_cmd[i]==(SEC_KEY_WRITE_CMD|((id-1)<<(v==2?8:3))|(1<<(v==2?4:2))|i));
   assert(p.key_value[i]==((u32)key[3*i]<<16|key[3*i+1]<<8|key[3*i+2]));
  }
  u32 cfg=v==2?0x6c:v?0x424:0x24;
  assert(p.regs[cfg/4]&BIT(26));
  epon_llid_decrypt(&p,id-1,false);assert(!(p.regs[cfg/4]&BIT(26)));
  struct xpon_report_config r={.queue=7,.set=2,.sets=3,.threshold_tq=0xabcd};
  assert(!airoha_epon_report_rw(&p,id,&r,true));
  u32 rpt=v==2?0x128:v?0x48c:0x68;
  assert((p.regs[rpt/4]>>(v?30:14))==3);
  u32 qcfg=v==2?0x12c:0x6c;
  assert(p.regs[qcfg/4]==(BIT(31)|BIT(30)|(v==2?31<<24:7<<3)|(2<<6)|7|(0xabcd<<8)));
  if(v==1)assert(p.regs[0x490/4]==3);
  p.keys=0;fail_key=true;assert(airoha_mac_set_llid_key(&x,id,0,key,n)==-110);
  assert(!(p.regs[cfg/4]&BIT(26)));fail_key=false;
  assert(airoha_mac_set_llid_key(&x,id,2,key,n)==-EINVAL);
  assert(airoha_mac_set_llid_key(&x,id,0,key,n==3?9:3)==-EINVAL);
 }
 puts("IEEE registers: legacy/EN7580/AN758x LLID31, key mailboxes, decrypt enable and REPORT banks PASS");
 return 0;
}
'''


def source(mac, registers):
    code = SHIM + registers
    code += section(mac, "static u32 epon_reg_offset", "static inline u32 epon_rr")
    code += MMIO
    code += section(mac, "static inline unsigned int ieee_llid_count", "/* ---------------- SCU")
    code += section(mac, "static u32 epon_llid_off", "static int epon_program_mac")
    code += section(mac, "static int airoha_mac_set_llid_key", "static int airoha_mac_set_llid_admin")
    code += section(mac, "static int airoha_epon_report_rw", "static int airoha_mac_get_report")
    return code + TESTS


PHY_SHIM = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define BIT(n) (1UL<<(n))
#define GENMASK(h,l) (((uint32_t)-1>>(31-(h))) & ((uint32_t)-1<<(l)))
#define FIELD_GET(m,v) (((v)&(m))>>__builtin_ctz(m))
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
typedef uint8_t u8;typedef uint16_t u16;typedef uint32_t u32;
struct airoha_xpon_phy_step {u32 reg,mask,value;};
enum {AIROHA_AN7581,AIROHA_AN7583};
enum {AIROHA_XPON_PHY_SUBMODE_EPON,AIROHA_XPON_PHY_SUBMODE_XEPON_10G_1G,
 AIROHA_XPON_PHY_SUBMODE_XEPON_10G_10G,AIROHA_XPON_PHY_SUBMODE_XGSPON};
'''

PHY_DEVICE = r'''
struct airoha_an758x_xgspon {const struct an758x_xgs_data *data;int variant;bool calibrated,parked;};
struct phy_soc {u32 pma_offset;};
struct airoha_xpon_phy {struct airoha_an758x_xgspon *xgspon;struct phy_soc *soc;int submode;u32 trans_invert,regs[0x10000/4];};
static u32 airoha_xpon_phy_read(struct airoha_xpon_phy *p,u32 r) {assert(r<sizeof(p->regs));return p->regs[r/4];}
static void airoha_xpon_phy_write(struct airoha_xpon_phy *p,u32 r,u32 v) {assert(r<sizeof(p->regs));p->regs[r/4]=v;}
static void airoha_xpon_phy_rmw(struct airoha_xpon_phy *p,u32 r,u32 m,u32 v) {airoha_xpon_phy_write(p,r,(airoha_xpon_phy_read(p,r)&~m)|(v&m));}
#define usleep_range(a,b) ((void)0)
'''

PHY_TESTS = r'''
static void check_seq(struct an758x_xgs_seq s,int variant) {
 for(size_t i=0;i<s.count;i++) {
  const struct airoha_xpon_phy_step *p=&s.steps[i];
  if(p->reg==0xffff){assert(!p->mask&&p->value);continue;}
  assert(!(p->reg&3)&&!(p->value&~p->mask));
  assert(p->reg>=(variant?0xe000:0xa000)&&p->reg<(variant?0x10000:0xc000));
 }
}
int main(void) {
 for(int variant=0;variant<2;variant++)for(int mode=0;mode<4;mode++) {
  struct airoha_an758x_xgspon x={.variant=variant,.calibrated=true};
  struct phy_soc soc={.pma_offset=variant?0xf000:0xb000};
  struct airoha_xpon_phy p={.xgspon=&x,.soc=&soc,.submode=mode};
  x.data=an758x_mode_data(&p);assert(x.data->init.count>200);
  assert(x.data->lowrate==(mode==0));assert(an758x_wan_mode(&p)==(mode==0?1:mode==1?6:mode==2?7:10));
  check_seq(x.data->init,variant);check_seq(x.data->rx_start,variant);
  check_seq(x.data->rx_ref,variant);check_seq(x.data->rx_cal,variant);
  check_seq(x.data->rx_cal_e1,variant);check_seq(x.data->rx_finish,variant);
  check_seq(x.data->rx_connect,variant);check_seq(x.data->rx_disconnect,variant);
  check_seq(x.data->eye_setup,variant);check_seq(x.data->eye_cal,variant);
  assert(!an758x_ready(&p));
  if(mode==0)p.regs[XPON_PHYSTA1/4]=XPON_PHYSTA1_READY<<18;
  else if(mode<3)p.regs[AN758X_XEPON_SYNC/4]=BIT(31);
  else {p.regs[AN758X_PCS_SYNC/4]=BIT(1);p.regs[AN758X_PHYA_READY/4]=1;
   p.regs[(soc.pma_offset+AN758X_RX_FREQ)/4]=1;p.regs[(soc.pma_offset+AN758X_TX_PLL_STATUS)/4]=BIT(16);}
  assert(an758x_ready(&p));
  u32 los=mode==0?XPON_TRANS_STATUS:mode<3?AN758X_XEPON_SFP_STATUS:AN758X_SFP_STATUS;
  p.regs[los/4]=mode>0&&mode<3?BIT(28):BIT(0);assert(an758x_los(&p)&&!an758x_ready(&p));p.regs[los/4]=0;
  x.parked=true;assert(!an758x_ready(&p));x.parked=false;
  an758x_pcs_reset(&p,true);an758x_rx_enable(&p,true);
  if(mode==0)assert(p.regs[XPON_PHYFWREADY/4]&1);
  else if(mode<3)assert(p.regs[0x1034/4]==1&&(p.regs[0x101c/4]&2)&&!p.regs[0xa0c/4]);
  else assert(p.regs[0xa0c/4]==3&&(p.regs[0xa04/4]&BIT(16))&&!p.regs[0x1034/4]);
  an758x_rx_enable(&p,false);an758x_pcs_reset(&p,false);
  assert(!(p.regs[XPON_PHYFWREADY/4]&1));
 }
 puts("AN7581/AN7583 PHY: per-mode profiles, PMA/ANA bounds, WAN/PCS selection, LOS and ready gating PASS");
 return 0;
}
'''


def phy_source(root):
    base = root / "drivers/phy/xpon/airoha"
    an = (base / "an758x-xgspon.c").read_text()
    header = (base / "xpon.h").read_text()
    defines = []
    continuation = False
    for line in header.splitlines():
        if line.startswith("#define") or continuation:
            defines.append(line)
            continuation = line.endswith("\\")
    code = PHY_SHIM + "\n".join(defines) + "\n"
    code += section(an, "#define AN758X_RX_CTRL", "struct airoha_an758x_xgspon {")
    code += section(an, "static const struct airoha_xpon_phy_step", '#include "an758x-epon.h"')
    code += (base / "an758x-epon.h").read_text() + PHY_DEVICE
    code += section(an, "static bool an758x_is_xepon", "static void an758x_run")
    code += section(an, "static u32 an758x_pma_read", "static void an758x_pma_rmw")
    code += section(an, "static bool an758x_los", "static void an758x_update_tx")
    code += section(an, "static void an758x_pcs_reset", "static void an758x_park_rx")
    return code + PHY_TESTS


EN7580_TESTS = r'''
static void check_seq(struct en7580_phy_sequence s) {
 for(size_t i=0;i<s.count;i++) {
  const struct en7580_phy_step *p=&s.steps[i];
  if(p->reg==0xffff){assert(!p->mask&&p->value);continue;}
  assert(p->reg>=0x3000&&p->reg<0x4000&&!(p->reg&3)&&!(p->value&~p->mask));
 }
}
int main(void) {
 const struct en7580_phy_profile *profiles[]={&en7580_epon_profile,
  &en7580_xepon_asym_profile,&en7580_xepon_sym_profile,&en7580_xgspon_profile};
 for(int mode=0;mode<4;mode++) {
  struct en7580_xpon_phy x={.profile=profiles[mode],.xgspon_calibrated=true};
  struct airoha_xpon_phy p={.soc_priv=&x,.submode=mode};
  check_seq(x.profile->init);check_seq(x.profile->rx_cal);check_seq(x.profile->rx_finish);
  check_seq(x.profile->rx_connect);check_seq(x.profile->rx_disconnect);
  check_seq(x.profile->eye_setup);check_seq(x.profile->eye_cal);
  assert(!en7580_phy_ready(&p));
  p.regs[EN7580_PHY_TX_PLL_STATUS/4]=BIT(16);p.regs[EN7580_PHY_RX_FREQ_STATUS/4]=1;
  if(mode<3)p.regs[EN7580_XEPON_SYNC/4]=BIT(31);
  else {p.regs[EN7580_PHY_PHYA_READY/4]=1;p.regs[EN7580_PHY_PCS_SYNC/4]=BIT(1);}
  assert(en7580_phy_ready(&p));
  u32 los=mode<3?EN7580_XEPON_SFP_STATUS:EN7580_PHY_SFP_STATUS;
  p.regs[los/4]=mode<3?BIT(28):BIT(0);assert(en7580_phy_los(&p));p.regs[los/4]=0;
  x.xgspon_rx_parked=true;assert(!en7580_phy_ready(&p));x.xgspon_rx_parked=false;
  en7580_phy_pcs_reset(&p);en7580_phy_rx_enable(&p,true);
  assert(p.regs[en7580_phy_reset_reg(&p)/4]==(mode<3?1:3));
  if(mode<3)assert(!p.regs[0xa0c/4]&&(p.regs[0x101c/4]&2));
  else assert(!p.regs[0x1034/4]&&(p.regs[0xa04/4]&BIT(16)));
 }
 puts("EN7580 PHY: 1G/10G profiles, PMA bounds, XEPON PCS and receiver gating PASS");return 0;
}
'''


def en7580_source(root):
    base = root / "drivers/phy/xpon/airoha"
    en = (base / "en7580.c").read_text()
    code = PHY_SHIM
    code += section(en, "#define EN7580_XPON_PHY_PCS_MIN_SIZE", "struct en7580_phy_profile;")
    code += section(en, "struct en7580_phy_step {", '#include "en7580-epon.h"')
    code += (base / "en7580-epon.h").read_text()
    code += r'''
struct en7580_xpon_phy {const struct en7580_phy_profile *profile;bool xgspon_calibrated,xgspon_rx_parked;};
struct airoha_xpon_phy {void *soc_priv;int submode;u32 regs[0x4000/4];};
static u32 airoha_xpon_phy_read(struct airoha_xpon_phy *p,u32 r) {assert(r<sizeof(p->regs));return p->regs[r/4];}
static void airoha_xpon_phy_write(struct airoha_xpon_phy *p,u32 r,u32 v) {assert(r<sizeof(p->regs));p->regs[r/4]=v;}
static void airoha_xpon_phy_rmw(struct airoha_xpon_phy *p,u32 r,u32 m,u32 v) {airoha_xpon_phy_write(p,r,(airoha_xpon_phy_read(p,r)&~m)|(v&m));}
#define usleep_range(a,b) ((void)0)
'''
    code += section(en, "#define EN7580_XEPON_RX_CTRL", "static int en7580_phy_get_link_state")
    code += section(en, "static void en7580_phy_pcs_reset", "static void en7580_phy_mask_interrupts")
    return code + EN7580_TESTS


FE_SHIM = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
#define BIT(n) (1UL<<(n))
#define EINVAL 22
#define EOPNOTSUPP 95
#define AIROHA_GDM2_IDX 2
#define REG_GDM_TXCHN_EN(n) 0
#define REG_GDM_RXCHN_EN(n) 1
#define REG_CDM_HWF_CHN_EN(n) 2
#define airoha_is(e,s) false
#define hweight32(v) __builtin_popcount(v)
#define netdev_dbg(...) ((void)0)
struct net_device {int unused;};
struct airoha_eth {struct {bool legacy_qdma;} *soc;u32 regs[3];};
struct airoha_gdm_dev {struct airoha_eth *eth;int xpon_mode;u32 closed;};
static struct {bool legacy_qdma;} soc;
static struct airoha_eth eth;
static struct airoha_gdm_dev dev={.eth=&eth};
static int airoha_validate_xpon_gdm2(struct net_device *n,struct airoha_gdm_dev **d) {(void)n;*d=&dev;return 0;}
static int airoha_xpon_fe_mode(struct airoha_eth *e,int mode,enum airoha_xpon_fe_mode *m) {(void)e;*m=mode;return 0;}
static bool fail_open;
static int airoha_xpon_qdma_channel_close(struct airoha_gdm_dev *d,unsigned c,bool close) {
 if(fail_open&&!close)return -5;
 if(close){assert(!(eth.regs[0]&BIT(c))&&!(eth.regs[2]&BIT(c)));d->closed|=BIT(c);}
 else d->closed&=~BIT(c);return 0;
}
static void airoha_fe_rmw(struct airoha_eth *e,u32 r,u32 m,u32 v) {e->regs[r]=(e->regs[r]&~m)|(v&m);}
static u32 airoha_fe_rr(struct airoha_eth *e,u32 r) {return e->regs[r];}
static void airoha_eth_update_gpon_pse_buf(struct airoha_gdm_dev *d,unsigned n) {(void)d;(void)n;}
static int airoha_qdma_set_gpon_dba_report(struct net_device *n,unsigned c,bool en) {(void)n;(void)c;(void)en;return 0;}
'''

FE_TESTS = r'''
int main(void) {
 struct net_device n={};eth.soc=(void*)&soc;dev.xpon_mode=AIROHA_XPON_FE_IEEE_10G;dev.closed=0xffffffff;
 assert(!airoha_xpon_set_tcont_channel(&n,31,true));
 assert(eth.regs[0]==BIT(31)&&eth.regs[1]==BIT(31)&&eth.regs[2]==BIT(31));assert(!(dev.closed&BIT(31)));
 assert(!airoha_xpon_set_tcont_channel(&n,0,true));
 assert(!airoha_xpon_set_tcont_channel(&n,31,false));
 assert(eth.regs[0]==1&&eth.regs[1]==1&&eth.regs[2]==1&&(dev.closed&BIT(31)));
 fail_open=true;assert(airoha_xpon_set_tcont_channel(&n,30,true)==-5);
 assert(eth.regs[0]==1&&eth.regs[1]==1&&eth.regs[2]==1);fail_open=false;
 assert(airoha_xpon_set_tcont_channel(&n,32,true)==-EINVAL);
 assert(!airoha_xpon_set_tcont_channel(&n,0,false));
 dev.xpon_mode=AIROHA_XPON_FE_ITU_10G;assert(!airoha_xpon_set_tcont_channel(&n,1,true));
 assert(eth.regs[0]==2&&!eth.regs[1]&&!eth.regs[2]);
 puts("10G FE: LLID31 TX/RX/HWF and queue gating, failed open, GPON behavior preserved PASS");return 0;
}
'''


def fe_source(root):
    fe = (root / "drivers/net/ethernet/airoha/airoha_eth_xpon.c").read_text()
    enum = section(fe, "enum airoha_xpon_fe_mode {", "struct airoha_eth_xpon_ops")
    return (enum + FE_SHIM +
            section(fe, "static int airoha_xpon_set_tcont_channel", "static int airoha_xpon_register_link") +
            FE_TESTS)
