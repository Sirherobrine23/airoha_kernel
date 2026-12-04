#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression tests for the actual EPON MAC/OAM functions.

Run from a kernel checkout: tools/testing/airoha/epon.py --sanitize
The harness substitutes MMIO, MAC initialization, workqueues and networking operations. It does
not emulate an optical PHY, QDMA timings or an OLT, and cannot validate them.
"""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import sys

sys.dont_write_bytecode = True
import epon_hw

ROOT = Path(__file__).resolve().parents[3]

MPCP_SHIM = r'''

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
#define BIT(n) (1UL << (n))
#define GENMASK(h,l) ((0xffffffffUL >> (31-(h))) & (0xffffffffUL << (l)))
#define min_t(t,a,b) ((t)(a)<(t)(b)?(t)(a):(t)(b))
#define FIELD_GET(mask,val) (((val) & (mask)) >> __builtin_ctzl(mask))
#define ETH_ALEN 6
#define XPON_LINK_DISABLED 0
#define XPON_LINK_REGISTERING 1
#define XPON_LINK_REGISTERED 2
#define XPON_REGISTRATION_OPERATIONAL 1
#define XPON_REGISTRATION_DISCOVERY 0
#define XPON_TECH_EPON 2
#define XPON_TECH_XEPON 5
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x)=(v))
#define XPON_REGISTRATION_DOWN 0
#define dev_err(...) ((void)0)
#define spin_lock_irqsave(l,f) ((void)(l),(f)=0)
#define spin_unlock_irqrestore(l,f) ((void)(l),(void)(f))
#define mutex_lock(l) ((void)(l))
#define mutex_unlock(l) ((void)(l))
#define set_bit(i,p) (*(p) |= BIT(i))
#define test_bit(i,p) (!!(*(p) & BIT(i)))
static bool test_and_clear_bit(int i, unsigned long *p) { bool b=test_bit(i,p); *p &= ~BIT(i); return b; }
#define msecs_to_jiffies(m) (m)
#define dev_warn_ratelimited(...) ((void)0)
#define ENODEV 19
#define time_after_eq(a,b) ((long)((a)-(b))>=0)
#define time_before(a,b) ((long)((a)-(b))<0)
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
struct work_struct {int queued;}; struct delayed_work {struct work_struct work;};
struct net_device {int unused;};
struct xpon_link_mode {int tech;};
static unsigned long jiffies=100;
static int get_random_u32_below(int max) {return max-1;}
static void schedule_work(struct work_struct *w) {w->queued=1;}
static void schedule_delayed_work(struct delayed_work *w, unsigned long t) {(void)t;w->work.queued=1;}
static bool xpon_tech_is_ieee(int tech) {return tech==2||tech==5;}
/* EPON / XEPON MAC registers (offset from EPON_REG_OFFSET) */
'''

MPCP_DEVICE = r'''
struct airoha_xpon_match_data {bool has_10g,ieee_v2;};
static const struct airoha_xpon_match_data legacy_data={},en7580_data={.has_10g=true},v2_data={.has_10g=true,.ieee_v2=true};
struct airoha_xpon {
 const struct airoha_xpon_match_data *data;
 bool started; struct xpon_link_mode mode; int lock, epon_lock;
 struct airoha_xpon_llid llid[32]; unsigned int registered_llids;
 unsigned long epon_retire_mask,epon_report_mask,epon_rearm_mask;
 struct work_struct epon_retire_work; struct delayed_work epon_watchdog;
 int epon_cmd_llid; unsigned long epon_cmd_deadline; void *dev; u8 epon_next_llid; bool epon_reset_pending;u16 epon_sync_time; void *xpon;
 u32 regs[512]; unsigned long retired; int last_registration, reports[32];
};
static unsigned ieee_llid_count(const struct airoha_xpon *p) {return p->data->has_10g?32:8;}
static u32 epon_rr(struct airoha_xpon *p,u32 off) {return p->regs[off/4];}
static void epon_wr(struct airoha_xpon *p,u32 off,u32 v) {
 if(off==EPON_INT_STATUS || off==XEPON_EN7580_INT_STATUS3) p->regs[off/4]&=~v;
 else if(off==EPON_LLID_DSCVRY_CTRL && (v>>30)) p->regs[off/4]=v&~DSCVRY_MPCP_CMD_DONE;
 else p->regs[off/4]=v;
}
static struct net_device *xpon_device_netdev(void *p) {return (struct net_device *)p;}
static int retire_failure=-1,reset_calls;
static int airoha_eth_set_xpon_tcont_channel(struct net_device *n,unsigned c,bool en) {(void)n;(void)c;(void)en;return 0;}
static int airoha_eth_xpon_retire_channel(struct net_device *ndev, int i) {if(i==retire_failure)return -5;((struct airoha_xpon*)ndev)->retired|=BIT(i);return 0;}
static void xpon_report_llid(void *p,int id,int v,const u8 *mac,int state,bool admin,int channel) {(void)v;(void)mac;(void)admin;(void)channel;((struct airoha_xpon*)p)->reports[id-1]=state;}
static void xpon_report_registration(void *p,int state) {((struct airoha_xpon*)p)->last_registration=state;}
static int epon_hw_prepare(struct airoha_xpon *p) {
 reset_calls++;
 p->epon_reset_pending=false;p->epon_cmd_llid=-1;p->epon_rearm_mask=0;
 p->regs[EPON_INT_EN/4]=0xffffffff;p->regs[XEPON_EN7580_INT_EN3/4]=0xffffff;
 p->regs[EPON_LLID_DSCVRY_CTRL/4]=DSCVRY_MPCP_CMD_DONE;return 0;
}
static void epon_hw_stop(struct airoha_xpon *p) {(void)p;}
'''

MPCP_TESTS = r'''
static void init(struct airoha_xpon *p,int tech) {
 memset(p,0,sizeof(*p));p->data=tech==5?&en7580_data:&legacy_data;p->mode.tech=tech;p->started=true;p->epon_cmd_llid=-1;p->epon_sync_time=EPON_SYNC_TIME_DEFAULT;p->xpon=p;
 p->regs[EPON_LLID_DSCVRY_CTRL/4]=DSCVRY_MPCP_CMD_DONE;
 p->regs[EPON_INT_EN/4]=0xffffffff;p->regs[XEPON_EN7580_INT_EN3/4]=0xffffff;
}
static void irq(struct airoha_xpon *p,u32 bits) {p->regs[EPON_INT_STATUS/4]|=bits;epon_handle_irq(p);}
static void complete(struct airoha_xpon *p,u32 bit) {p->regs[EPON_LLID_DSCVRY_CTRL/4]|=DSCVRY_MPCP_CMD_DONE;irq(p,bit);}
static void request(struct airoha_xpon *p,int i) {
 p->llid[i].admin_enabled=true;p->llid[i].deadline=jiffies;
 irq(p,EPON_INT_DISCV_GATE);assert(p->epon_cmd_llid==i);
 assert(p->llid[i].phase==AIROHA_EPON_REQUEST);
 assert(!(p->regs[EPON_LLID_DSCVRY_CTRL/4]&DSCVRY_MPCP_CMD_DONE));
 complete(p,EPON_INT_REG_REQ_DONE);assert(p->epon_cmd_llid==-1);
}
static void registration(struct airoha_xpon *p,int i,int flag,bool valid) {
 p->regs[epon_llid_off(p,i)/4]=(flag<<LLID_STS_RGST_FLG_SHIFT)|(valid?LLID_STS_VALID:0)|0x6001;
 if(i<8) irq(p,BIT(i+1));else {p->regs[XEPON_EN7580_INT_STATUS3/4]|=BIT(i-8);irq(p,0);}
}
int main(void) {
 struct airoha_xpon p;
 init(&p,2);request(&p,0);
 registration(&p,0,MPCP_REG_ACK,false);assert(!p.llid[0].valid && p.epon_cmd_llid==-1);
 registration(&p,0,MPCP_REG_ACK,true);assert(!p.llid[0].valid && p.epon_cmd_llid==0);
 assert(p.llid[0].phase==AIROHA_EPON_ACK_SENT);
 complete(&p,EPON_INT_REG_ACK_DONE);assert(p.llid[0].valid && p.registered_llids==1);
 assert(p.regs[epon_llid_off(&p,0)/4]>>30==2);
 epon_retire_work_fn(&p.epon_retire_work);assert(p.reports[0]==XPON_LINK_REGISTERED && p.last_registration==1);
 registration(&p,0,MPCP_REG_RE_REGISTER,true);
 assert(!p.llid[0].valid && p.epon_cmd_llid==-1 && p.llid[0].phase==AIROHA_EPON_ACK_PENDING);
 epon_retire_work_fn(&p.epon_retire_work);assert(p.retired&1);assert(p.reports[0]==XPON_LINK_REGISTERING);
 assert(p.epon_cmd_llid==0);complete(&p,EPON_INT_REG_ACK_DONE);assert(p.registered_llids==1);
 irq(&p,EPON_INT_MPCP_TIMEOUT);assert(!p.llid[0].valid && !p.registered_llids);
 epon_retire_work_fn(&p.epon_retire_work);assert(p.last_registration==0 && p.retired==0xff);
 p.llid[0].retry_gates=0;request(&p,0);registration(&p,0,MPCP_REG_NACK,false);
 epon_retire_work_fn(&p.epon_retire_work);irq(&p,EPON_INT_DISCV_GATE);assert(p.epon_cmd_llid==-1);
 assert(p.llid[0].deadline==jiffies+EPON_MPCP_SILENT_MS);
 p.llid[1].retry_gates=0;request(&p,1);assert(p.llid[1].phase==AIROHA_EPON_REQUEST);
 jiffies+=EPON_MPCP_RETRY_MS+1;epon_watchdog_fn(&p.epon_watchdog.work);
 assert(p.llid[1].phase==AIROHA_EPON_WAIT);
 init(&p,5);request(&p,31);registration(&p,31,MPCP_REG_ACK,true);complete(&p,EPON_INT_REG_ACK_DONE);
 assert(p.llid[31].valid && p.registered_llids==1);puts("MPCP: ACK sequencing, re-registration, timeout, silence, fairness, watchdog, LLID31 PASS");
 init(&p,2);request(&p,3);p.regs[EPON_TIME_DRFT_STAT/4]=0xff;irq(&p,EPON_INT_TIMEDRFT);
 assert(p.llid[3].phase==AIROHA_EPON_REQUEST);p.regs[EPON_TIME_DRFT_STAT/4]=0x20;irq(&p,EPON_INT_TIMEDRFT);
 assert(p.llid[3].phase==AIROHA_EPON_WAIT);p.started=false;irq(&p,EPON_INT_DISCV_GATE);assert(p.epon_cmd_llid==-1);
 puts("MPCP: drift filter and stopped IRQ PASS");
 init(&p,2);request(&p,0);registration(&p,0,MPCP_REG_ACK,true);
 p.llid[0].admin_enabled=false;epon_invalidate_llid(&p,0,false);
 complete(&p,EPON_INT_REG_ACK_DONE);assert(p.epon_cmd_llid==-1&&!p.llid[0].valid);
 init(&p,2);request(&p,0);registration(&p,0,MPCP_REG_ACK,true);
 p.llid[0].admin_enabled=false;epon_invalidate_llid(&p,0,false);
 jiffies+=EPON_MPCP_RETRY_MS+1;epon_watchdog_fn(&p.epon_watchdog.work);assert(p.epon_cmd_llid==-1);
 puts("MPCP: disabling an active command and missing completion PASS");
 init(&p,2);irq(&p,EPON_INT_DISCV_GATE);assert(p.regs[EPON_SYNC_TIME/4]==0x20);
 p.regs[EPON_SYNC_TIME/4]=0x30;irq(&p,EPON_INT_DISCV_GATE);assert(p.epon_sync_time==0x30);
 p.regs[EPON_SYNC_TIME/4]=0;irq(&p,EPON_INT_DISCV_GATE);assert(p.regs[EPON_SYNC_TIME/4]==0x30);
 p.regs[EPON_SYNC_TIME/4]=0xffff;irq(&p,EPON_INT_DISCV_GATE);assert(p.epon_sync_time==EPON_SYNC_TIME_MAX);
 assert(p.regs[EPON_TRX_ADJUST_TIME1/4]==0x008efff1);
 puts("MPCP: OLT sync timing, zero fallback and upper bound PASS");
 init(&p,2);request(&p,0);registration(&p,0,MPCP_REG_ACK,true);complete(&p,EPON_INT_REG_ACK_DONE);
 irq(&p,EPON_INT_MPCP_TIMEOUT);retire_failure=0;int resets=reset_calls;
 epon_retire_work_fn(&p.epon_retire_work);
 assert(p.epon_reset_pending && (p.epon_retire_mask&1) && reset_calls==resets);
 assert(p.reports[0]==XPON_LINK_REGISTERING && p.last_registration==0);
 retire_failure=-1;epon_retire_work_fn(&p.epon_retire_work);
 assert(!p.epon_reset_pending && reset_calls==resets+1 && p.retired==0xff);
 puts("MPCP: failed channel retirement blocks reset/rearm until successful retry PASS");
 init(&p,2);p.data=&v2_data;request(&p,31);registration(&p,31,MPCP_REG_ACK,true);complete(&p,EPON_INT_REG_ACK_DONE);
 assert(p.llid[31].valid);irq(&p,EPON_INT_MPCP_TIMEOUT);epon_retire_work_fn(&p.epon_retire_work);
 assert(p.retired==0xffffffffUL);puts("MPCP: AN7581/AN7583 1G supports 32 LLIDs and full-channel recovery PASS");return 0;
}
'''

OAM_SHIM = r'''
#define OAM_CODE_INFORMATION		0x00
#define OAM_CODE_EVENT_NOTIFICATION	0x01
#define OAM_CODE_VAR_REQUEST		0x02
#define OAM_CODE_VAR_RESPONSE		0x03
#define OAM_CODE_LOOPBACK_CTRL		0x04
#define OAM_CODE_ORG_SPECIFIC		0xfe

/* 802.3ah OAM flags */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;typedef uint16_t u16;typedef uint32_t u32;typedef uint64_t u64;typedef int16_t s16;typedef int64_t s64;
static s64 div_s64(s64 dividend,int32_t divisor) {return dividend/divisor;}
#define BIT(n) (1UL<<(n))
#define min_t(t,a,b) ((t)(a)<(t)(b)?(t)(a):(t)(b))
#define max_t(t,a,b) ((t)(a)>(t)(b)?(t)(a):(t)(b))
#define clamp_t(t,v,l,h) min_t(t,max_t(t,v,l),h)
#define READ_ONCE(x) (x)
#define ETH_ALEN 6
#define ETH_P_SLOW 0x8809
#define XPON_OAM_SUBTYPE 3
#define XPON_CTRL_F_OAM 32
#define XPON_EVENT_OAM 1
#define OAM_MAX_LINKS 32
#define EMSGSIZE 90
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
typedef u64 atomic64_t;
static void atomic64_inc(atomic64_t *p) {++*p;}
static void memzero_explicit(void *p,size_t n) {memset(p,0,n);}
static void ether_addr_copy(u8 *d,const u8 *s) {memcpy(d,s,6);}
static void put_unaligned_be16(u16 v,void *ptr) {u8 *p=ptr;p[0]=v>>8;p[1]=v;}
static void put_unaligned_be32(u32 v,void *ptr) {u8 *p=ptr;p[0]=v>>24;p[1]=v>>16;p[2]=v>>8;p[3]=v;}
static u16 get_unaligned_be16(const void *ptr) {const u8 *p=ptr;return p[0]*256+p[1];}
static u32 get_unaligned_be32(const void *ptr) {const u8 *p=ptr;return (u32)p[0]<<24|(u32)p[1]<<16|(u32)p[2]<<8|p[3];}
struct mutex {int unused;};struct work_struct {int unused;};struct delayed_work {struct work_struct work;};
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define to_delayed_work(w) container_of(w,struct delayed_work,work)
#define msecs_to_jiffies(m) (m)
#define time_after_eq(a,b) ((long)((a)-(b))>=0)
#define XPON_CTRL_OWNER_KERNEL 0
#define OAM_KEEPALIVE_MS 1000
#define OAM_PEER_TIMEOUT_MS 5000
static unsigned long jiffies;
static void schedule_delayed_work(struct delayed_work *w,unsigned long d) {(void)w;(void)d;}
#define OAM_FLAG_LINK_FAULT		BIT(0)
#define OAM_FLAG_DYING_GASP		BIT(1)
#define OAM_FLAG_CRITICAL_EVENT		BIT(2)
#define OAM_FLAG_LOCAL_EVALUATING	BIT(3)
#define OAM_FLAG_LOCAL_STABLE		BIT(4)
#define OAM_FLAG_REMOTE_EVALUATING	BIT(5)
#define OAM_FLAG_REMOTE_STABLE		BIT(6)

enum xpon_oam_disc_state {
	XPON_OAM_DISC_FAULT = 0,
	XPON_OAM_DISC_ACTIVE_SEND_LOCAL,
	XPON_OAM_DISC_PASSIVE_WAIT,
	XPON_OAM_DISC_SEND_LOCAL_REMOTE,
	XPON_OAM_DISC_SEND_LOCAL_REMOTE_OK,
	XPON_OAM_DISC_SEND_ANY,
};


struct net_device {u8 dev_addr[6];};
struct xpon_identity {u8 vendor_id[4];char equipment_id[21];u8 serial_number[8];char hw_version[32];char sw_version[2][32];char loid[25];char loid_password[13];};
struct xpon_optical_telemetry {int temp_mc;u32 voltage_uv,bias_ua,tx_power_nw,rx_power_nw;};
struct xpon_report_config {u32 threshold_tq;u8 sets,set,queue;};
struct xpon_device;
struct xpon_mac_ops {
 int (*set_llid_key)(struct xpon_device*,u16,u8,const u8*,size_t);
 int (*get_report)(struct xpon_device*,u16,struct xpon_report_config*);
 int (*set_report)(struct xpon_device*,u16,const struct xpon_report_config*);
};
struct xpon_link_mode {int tech;};
#define XPON_TECH_XEPON 5
struct xpon_device {int tech;struct {bool ctc_extension;} cfg;struct net_device netdev;struct {u8 mac_addr[6];} llids[32];
 struct {bool admin_enabled;} unis[4];int uni_count;struct {int owner;} oam_chan;const struct xpon_mac_ops *ops;};
static struct net_device *xpon_device_netdev(struct xpon_device *p) {return &p->netdev;}
static void xpon_device_get_mode(struct xpon_device *p,struct xpon_link_mode *m) {m->tech=p->tech;}
static struct xpon_identity identity={.loid="example-loid",.loid_password="pw"};
static void xpon_device_get_identity(struct xpon_device *p,struct xpon_identity *id) {(void)p;*id=identity;}
static struct xpon_optical_telemetry telemetry={.temp_mc=-1000};
static int xpon_optical_get_telemetry(struct xpon_device *p,struct xpon_optical_telemetry *t) {(void)p;*t=telemetry;return 0;}
static int xpon_uni_set_admin(struct xpon_device *p,u16 id,bool en) {if(!id||id>p->uni_count)return -1;p->unis[id-1].admin_enabled=en;return 0;}
static void xpon_queue_event(struct xpon_device *p,int event) {(void)p;(void)event;}
static u8 sent[256];static size_t sent_len;static int sent_count,key_calls;static u8 key_value[9],key_index;static size_t key_length;
static int xpon_ctrl_tx(void *ch,const void *data,size_t n,u16 id,u32 flags) {(void)ch;(void)id;(void)flags;memcpy(sent,data,n);sent_len=n;sent_count++;return 0;}
static void get_random_bytes(void *p,size_t n) {static u8 seq=1;memset(p,seq++,n);}
struct oam_link_ctx;
bool xpon_oam_ctc_match_oui(const u8 oui[3]);
void xpon_oam_ctc_info(struct oam_link_ctx *lc,const u8 *p,size_t n);
'''

OAM_TESTS = r'''
static struct xpon_report_config db[3][8];static int set_calls,fail_at;
static int get_report(struct xpon_device *p,u16 id,struct xpon_report_config *c) {(void)p;(void)id;*c=db[c->set][c->queue];return 0;}
static int set_report(struct xpon_device *p,u16 id,const struct xpon_report_config *c) {(void)p;(void)id;if(++set_calls==fail_at)return -1;db[c->set][c->queue]=*c;return 0;}
static int set_key(struct xpon_device *p,u16 id,u8 idx,const u8 *key,size_t n) {(void)p;assert(id==2&&(n==3||n==9));key_calls++;key_index=idx;key_length=n;memcpy(key_value,key,n);return 0;}
int main(void) {
 struct xpon_mac_ops ops={set_key,get_report,set_report};struct xpon_device xp={.cfg.ctc_extension=true,.uni_count=2,.ops=&ops};
 struct xpon_oam_ctx ctx={.xpon=&xp};struct oam_link_ctx *lc=&ctx.links[1];u8 info[44]={0};
 const struct {int temp_mc;u16 encoded;} temperatures[]={
  {0,0},{1000,0x100},{-1000,0xff00},{1250,0x140},{-1250,0xfec0},
  {1,0},{-1,0},{3907,1000},{-3907,0xfc18},
  {127999,0x7fff},{128000,0x7fff},{-128000,0x8000},{-128001,0x8000},
  {INT32_MAX,0x7fff},{INT32_MIN,0x8000}};
 for(size_t i=0;i<sizeof(temperatures)/sizeof(temperatures[0]);i++) {
  u8 ddm[10]={};telemetry.temp_mc=temperatures[i].temp_mc;
  assert(ctc_get_variable(&xp,0,CTC_EXT_ATTR,CTC_LEAF_OPTICAL_DDM,ddm)==10);
  assert(get_unaligned_be16(ddm)==temperatures[i].encoded);
 }
 puts("CTC DDM: signed temperature scaling, truncation and saturation PASS");
 lc->local_rev=1;lc->up=true;memcpy(xp.llids[1].mac_addr,"abcdef",6);oam_build_local_info(&ctx,lc);
 memcpy(info,lc->local_info,16);info[9]=0x22;
 assert(oam_parse_info(&ctx,lc,info,17,OAM_FLAG_LOCAL_STABLE));assert(lc->state!=XPON_OAM_DISC_SEND_ANY);
 memcpy(info+16,lc->local_info,16);info[16]=2;
 assert(oam_parse_info(&ctx,lc,info,33,OAM_FLAG_LOCAL_STABLE));assert(lc->state==XPON_OAM_DISC_SEND_ANY);
 oam_send_info_tlv(&ctx,2,lc,oam_info_flags(lc));assert(sent_len==60&&sent[18]==1&&sent[34]==2);
 assert(!memcmp(sent+6,"abcdef",6));assert(lc->local_rev==1);
 info[17]=255;assert(!oam_parse_info(&ctx,lc,info,33,OAM_FLAG_LOCAL_STABLE));info[17]=16;
 oam_reset_discovery(lc);assert(!lc->local_satisfied&&!lc->remote_valid&&!lc->loid_authenticated);
 puts("OAM: peer echo, stable handshake, per-LLID MAC, malformed TLV, reset PASS");
 ctx.active=true;lc->up=true;lc->last_rx=100;lc->loid_authenticated=true;lc->local_satisfied=true;
 jiffies=5099;oam_keepalive_work(&ctx.keepalive_work.work);assert(lc->loid_authenticated);
 jiffies=5100;oam_keepalive_work(&ctx.keepalive_work.work);assert(!lc->loid_authenticated&&!lc->local_satisfied&&lc->last_rx==0);
 puts("OAM: peer timeout clears discovery/authentication and restarts keepalive PASS");
 u8 auth[]={CTC_AUTH,1,0,1,1};xpon_oam_ctc_handle(&ctx,2,auth,sizeof(auth));
 assert(get_unaligned_be16(sent+23)==37);assert(!memcmp(sent+26,"example-loid",12));assert(!memcmp(sent+50,"pw",2));
 u8 success[]={CTC_AUTH,3,0,0};xpon_oam_ctc_handle(&ctx,2,success,sizeof(success));assert(lc->loid_authenticated);
 u8 failure[]={CTC_AUTH,4,0,1,2};xpon_oam_ctc_handle(&ctx,2,failure,sizeof(failure));assert(!lc->loid_authenticated);
 u8 churn[]={CTC_CHURNING,0,0};xpon_oam_ctc_handle(&ctx,2,churn,sizeof(churn));assert(key_calls==1&&key_index==1&&key_length==3);
 u8 original[3];memcpy(original,key_value,3);xpon_oam_ctc_handle(&ctx,2,churn,sizeof(churn));assert(key_calls==2&&!memcmp(original,key_value,3));
 churn[2]=1;xpon_oam_ctc_handle(&ctx,2,churn,sizeof(churn));assert(key_index==0&&memcmp(original,key_value,3));
 xp.tech=XPON_TECH_XEPON;churn[2]=0;xpon_oam_ctc_handle(&ctx,2,churn,sizeof(churn));
 assert(key_length==9&&sent_len==60&&key_index==1&&!memcmp(sent+24,key_value,9));u8 xepon_key[9];memcpy(xepon_key,key_value,9);
 xpon_oam_ctc_handle(&ctx,2,churn,sizeof(churn));assert(!memcmp(xepon_key,key_value,9));xp.tech=0;
 puts("CTC: XEPON nine-byte key loading, reply length and retry idempotence PASS");
 puts("CTC: LOID length, auth success/failure, inactive key and retry idempotence PASS");
 u8 badset[]={CTC_SET_REQ,CTC_EXT_ATTR,0,0x99,1,1,0};xpon_oam_ctc_handle(&ctx,2,badset,sizeof(badset));assert(sent[25]==CTC_BAD_PARAMETER);
 u8 set[]={CTC_SET_REQ,CTC_OBJECT_V1,0,1,1,2,CTC_STD_ACTION,0,5,4,0,0,0,1,0};
 xpon_oam_ctc_handle(&ctx,2,set,sizeof(set));assert(xp.unis[1].admin_enabled&&!xp.unis[0].admin_enabled);
 int count=sent_count;set[9]=100;xpon_oam_ctc_handle(&ctx,2,set,sizeof(set));assert(sent_count==count);
 puts("CTC: unknown SET rejected, UNI object selection, truncated request PASS");
 for(int i=0;i<3;i++)for(int q=0;q<8;q++)db[i][q]=(struct xpon_report_config){.sets=1,.set=i,.queue=q,.threshold_tq=17};
 u8 dba[]={0x0a,2,2,1,0x12,0x34,0};xpon_oam_ctc_handle(&ctx,2,dba,sizeof(dba));
 assert(db[0][0].threshold_tq==0x1234&&db[0][1].threshold_tq==0&&sent[23]==1);
 set_calls=0;fail_at=2;dba[4]=0x56;xpon_oam_ctc_handle(&ctx,2,dba,sizeof(dba));
 assert(sent[23]==0&&db[0][0].threshold_tq==0x1234);
 int calls=set_calls;dba[3]=0xff;xpon_oam_ctc_handle(&ctx,2,dba,4);assert(set_calls==calls);
 puts("CTC DBA: thresholds, negative ACK and rollback, prevalidation PASS");
 unsigned int seed=12345;u8 fuzz[128];
 for(int trial=0;trial<10000;trial++) {
  for(unsigned int i=0;i<sizeof(fuzz);i++){seed=seed*1664525+1013904223;fuzz[i]=seed>>24;}
  size_t size=seed%sizeof(fuzz);
  xpon_oam_ctc_handle(&ctx,2,fuzz,size);oam_parse_info(&ctx,lc,fuzz,size,0);
 }
 puts("OAM/CTC: 10000 malformed/random PDUs PASS");
 return 0;
}
'''

ROUTING_SHIM = r'''

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define READ_ONCE(x) (x)
#define IS_ERR_OR_NULL(x) (!(x))
#define XPON_LINK_REGISTERED 2
#define XPON_CTRL_F_OMCI 16
#define XPON_CTRL_F_OAM 32
#define XPON_ENDPOINT_LLID 2
#define XPON_ENDPOINT_GEM 1
#define ENODEV 19
#define ENOLINK 67
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
typedef uint16_t u16;typedef uint8_t u8;typedef uint32_t u32;
struct sk_buff {int tag;};struct net_device {int unused;};
struct xpon_device;
struct xpon_netdev_ops {int (*ctrl_xmit)(struct net_device*,struct sk_buff*,u16,u8,u32);};
struct xpon_netdev_link {struct xpon_device *xpon;struct net_device *netdev;struct xpon_netdev_ops *ops;};
struct xpon_llid_info {u8 state,hw_channel;u16 llid;};
struct xpon_device {struct xpon_netdev_link *netlink;struct {u16 max_llids;}limits;struct xpon_llid_info llids[32];bool unregistering;int omci_chan,oam_chan;bool ieee;};
static int tx_channel,tx_port,rx_id,delivered_id,freed;
static void dev_kfree_skb_any(struct sk_buff *s) {(void)s;freed++;}
static bool xpon_mode_is_ieee(struct xpon_device *x) {return x->ieee;}
static int tx(struct net_device *d,struct sk_buff *s,u16 port,u8 channel,u32 f) {(void)d;(void)s;(void)f;tx_channel=channel;tx_port=port;return 0;}
static void xpon_ctrl_rx(int *ch,struct sk_buff *s,u16 id,u32 f) {(void)ch;(void)s;(void)f;rx_id=id;}
static bool xpon_endpoint_deliver(struct xpon_device *x,u8 type,u16 id,struct sk_buff *s) {(void)x;(void)type;(void)s;delivered_id=id;return true;}
'''

ROUTING_TESTS = r'''
int main(void) {
 struct xpon_netdev_ops ops={.ctrl_xmit=tx};struct net_device n;
 struct xpon_device x={.limits.max_llids=32,.ieee=true};struct xpon_netdev_link l={.xpon=&x,.netdev=&n,.ops=&ops};x.netlink=&l;
 struct sk_buff s; x.llids[1]=(struct xpon_llid_info){.state=2,.hw_channel=17,.llid=0x7777};
 assert(xpon_netdev_llid_registered(&l,17));assert(!xpon_netdev_llid_registered(&l,0));
 assert(!xpon_netdev_ctrl_xmit(&x,&s,2,0,XPON_CTRL_F_OAM));assert(tx_channel==17&&tx_port==0);
 assert(xpon_netdev_ctrl_xmit(&x,&s,1,0,XPON_CTRL_F_OAM)==-ENOLINK&&freed==1);
 assert(xpon_netdev_rx_ctrl(&l,&s,0x3456,17,XPON_CTRL_F_OAM));assert(rx_id==2);
 assert(xpon_netdev_rx_ctrl(&l,&s,0,16,XPON_CTRL_F_OAM));assert(freed==2&&rx_id==2);
 assert(xpon_netdev_rx_data(&l,&s,0,17));assert(delivered_id==2);
 x.llids[1].llid=0x7778;assert(xpon_netdev_rx_data(&l,&s,0,17));assert(delivered_id==2);
 x.llids[1].state=0;assert(xpon_netdev_rx_data(&l,&s,0,17));assert(freed==3);
 x.ieee=false;assert(!xpon_netdev_ctrl_xmit(&x,&s,44,5,XPON_CTRL_F_OMCI));assert(tx_channel==5&&tx_port==44);
 assert(xpon_netdev_rx_ctrl(&l,&s,44,5,XPON_CTRL_F_OMCI));assert(rx_id==44);
 puts("Routing: local ID/channel mapping, invalid LLID drops, reassignment, GPON preserved PASS");return 0;
}
'''

def section(text, start, end):
    return text[text.index(start):text.index(end, text.index(start))]


def sources():
    mac = (ROOT / "drivers/net/ethernet/airoha/airoha_xpon.c").read_text()
    regs = (ROOT / "drivers/net/ethernet/airoha/airoha_xpon.h").read_text()
    header = section(regs, "/* EPON / XEPON MAC registers", "#define XEPON_MAX_LLID")
    header += "#define XEPON_MAX_LLID 32\n"
    yield "registers", epon_hw.source(mac, header)
    yield "phy", epon_hw.phy_source(ROOT)
    yield "en7580", epon_hw.en7580_source(ROOT)
    yield "fe", epon_hw.fe_source(ROOT)
    phase = section(mac, "enum airoha_epon_phase", "struct airoha_xpon {")
    funcs = section(mac, "static u32 epon_llid_off", "static int epon_program_mac")
    funcs += section(mac, "/* All MPCP commands", "static int epon_hw_prepare")
    funcs += section(mac, "static void epon_retire_work_fn", "/* ---------------- Time of Day")
    yield "mpcp", MPCP_SHIM + header + phase + MPCP_DEVICE + funcs + MPCP_TESTS

    core = (ROOT / "net/xpon/oam/core.c").read_text()
    ctc = (ROOT / "net/xpon/oam/ctc.c").read_text()
    internal = (ROOT / "net/xpon/oam/internal.h").read_text()
    structs = section(internal, "struct oam_link_ctx", "int xpon_oam_send_pdu")
    funcs = section(core, "static const u8 oam_slow_proto_mac", "static void oam_handle_rx")
    ctc = "\n".join(line for line in ctc.splitlines() if not line.startswith("#include"))
    funcs += section(core, "static void oam_keepalive_work", "int xpon_oam_init")
    yield "oam", OAM_SHIM + structs + funcs + ctc + OAM_TESTS

    netdev = (ROOT / "net/xpon/netdev.c").read_text()
    funcs = section(netdev, "bool xpon_netdev_llid_registered", "int xpon_ethtool_get_link_ksettings")
    funcs = "\n".join(line for line in funcs.splitlines() if not line.startswith("EXPORT_SYMBOL"))
    yield "routing", ROUTING_SHIM + funcs + ROUTING_TESTS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    compiler = shlex.split(os.environ.get("CC", "clang" if shutil.which("clang") else "cc"))
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-g"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined"]
    with tempfile.TemporaryDirectory(prefix="airoha-epon-") as directory:
        for name, source in sources():
            cfile = Path(directory) / (name + ".c")
            binary = Path(directory) / name
            cfile.write_text(source)
            subprocess.run(compiler + flags + [str(cfile), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
