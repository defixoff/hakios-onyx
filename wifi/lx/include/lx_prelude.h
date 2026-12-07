/*
 * Included before every file of the driver. FreeBSD's 802.11 headers define the access categories
 * (WME_AC_BE ...) as macros and ath11k's core.h declares them as an enumeration with the same values:
 * the headers are read first, here, and the macros dropped, so the driver's own declaration stands.
 */
#include <net/mac80211.h>
#undef WME_AC_BE
#undef WME_AC_BK
#undef WME_AC_VI
#undef WME_AC_VO
#undef WME_NUM_AC
#include <lx_more.h>

#ifndef RCU_LOCKDEP_WARN
#define RCU_LOCKDEP_WARN(c, s) do { (void)(c); } while (0)
#endif

/* --- ath12k Linux 7.0 compat --- */
#ifndef LIST_HEAD_INIT
#define LIST_HEAD_INIT(name) { &(name), &(name) }
#endif
#ifndef KHZ_TO_MHZ
#define KHZ_TO_MHZ(freq) ((freq) / 1000)
#endif
#ifndef rcu_read_lock_any_held
#define rcu_read_lock_any_held() (1)
#endif
#ifndef kmalloc_objs
#define kmalloc_objs(type, count, ...) kcalloc((count), sizeof(type), GFP_KERNEL)
#endif
#ifndef WLAN_EXT_CAPA11_BCN_PROTECT
#define WLAN_EXT_CAPA11_BCN_PROTECT 0x04
#endif
#ifndef WLAN_EID_NON_TX_BSSID_CAP
#define WLAN_EID_NON_TX_BSSID_CAP 83
#endif
#ifndef WLAN_ACTION_ADDBA_RESP
#define WLAN_ACTION_ADDBA_RESP 1
#endif
#ifndef IEEE80211_EHT_OPER_MCS15_DISABLE
#define IEEE80211_EHT_OPER_MCS15_DISABLE 0x80
#endif
#ifndef IEEE80211_EHT_PHY_CAP4_PSR_SR_SUPP
#define IEEE80211_EHT_PHY_CAP4_PSR_SR_SUPP 0x01
#endif
#ifndef IEEE80211_TPE_EIRP_ENTRIES_320MHZ
#define IEEE80211_TPE_EIRP_ENTRIES_320MHZ 5
#endif
#ifndef IEEE80211_TPE_PSD_ENTRIES_320MHZ
#define IEEE80211_TPE_PSD_ENTRIES_320MHZ 16
#endif
#ifndef cleanup_spinlock_bh_t
typedef spinlock_t *cleanup_spinlock_bh_t;
static inline cleanup_spinlock_bh_t cleanup_spinlock_bh_create(spinlock_t *l) { spin_lock_bh(l); return l; }
static inline void cleanup_spinlock_bh_destroy(cleanup_spinlock_bh_t *l) { if (*l) spin_unlock_bh(*l); }
#endif
static inline void lx_list_cut_before(struct list_head *list, struct list_head *head, struct list_head *entry) {
	if (head->next == entry) { INIT_LIST_HEAD(list); return; }
	list->next = head->next;
	list->next->prev = list;
	list->prev = entry->prev;
	list->prev->next = list;
	head->next = entry;
	entry->prev = head;
}
#ifndef list_cut_before
#define list_cut_before lx_list_cut_before
#endif
static inline int skb_cow_data(struct sk_buff *skb, int tailbits, struct sk_buff **trailer) {
	if (trailer) *trailer = skb;
	return 0;
}
static inline void *pskb_put(struct sk_buff *skb, struct sk_buff *tail, int len) {
	(void)tail;
	return skb_put(skb, len);
}
static inline unsigned int ieee80211_emlsr_pad_delay_in_us(u16 eml_cap) { (void)eml_cap; return 0; }
static inline unsigned int ieee80211_emlsr_trans_delay_in_us(u16 eml_cap) { (void)eml_cap; return 0; }
static inline unsigned int ieee80211_eml_trans_timeout_in_us(u16 eml_cap) { (void)eml_cap; return 0; }

static inline u8 ieee80211_eht_mcs_nss_size(const struct ieee80211_he_cap_elem *he_cap,
    const struct ieee80211_eht_cap_elem_fixed *eht_cap, bool from_ap) {
	(void)he_cap; (void)eht_cap; (void)from_ap;
	return 4;
}
