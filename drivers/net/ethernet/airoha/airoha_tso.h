/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _AIROHA_TSO_H
#define _AIROHA_TSO_H

#include "airoha_eth.h"

enum airoha_tso_version airoha_tso_version(struct airoha_eth *eth);
netdev_features_t airoha_tso_features_check(struct sk_buff *skb,
					    struct net_device *dev,
					    netdev_features_t features);
int airoha_tso_prepare(struct sk_buff *skb);

static inline bool airoha_tso_is_v1(struct airoha_eth *eth)
{
	return airoha_tso_version(eth) == AIROHA_TSO_V1;
}

#endif /* _AIROHA_TSO_H */
