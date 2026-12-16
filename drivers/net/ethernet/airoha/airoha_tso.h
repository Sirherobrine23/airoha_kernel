/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _AIROHA_TSO_H
#define _AIROHA_TSO_H

#include "airoha_eth.h"

enum airoha_tso_version airoha_tso_version(struct airoha_eth *eth);
int airoha_tso_get_sset_count(struct airoha_eth *eth);
void airoha_tso_get_strings(struct airoha_eth *eth, u8 **data);
void airoha_tso_get_stats(struct airoha_eth *eth, u64 *data);
netdev_features_t airoha_tso_features_check(struct sk_buff *skb,
					    struct net_device *dev,
					    netdev_features_t features);
int airoha_tso_prepare(struct sk_buff *skb);
int airoha_tso_init(struct airoha_eth *eth);
void airoha_tso_cleanup(struct airoha_eth *eth);
void airoha_tso_flush(struct airoha_eth *eth, struct net_device *stopping);
netdev_tx_t airoha_tso_xmit(struct sk_buff *skb, struct net_device *dev,
			    unsigned int ring, u32 msg0, u32 msg1);

static inline bool airoha_tso_is_v1(struct airoha_eth *eth)
{
	return airoha_tso_version(eth) == AIROHA_TSO_V1;
}

static inline bool airoha_tso_is_v2(struct airoha_eth *eth)
{
	return airoha_tso_version(eth) == AIROHA_TSO_V2;
}

#endif /* _AIROHA_TSO_H */
