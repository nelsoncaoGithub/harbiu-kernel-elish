#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/file.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/spinlock.h>
#include <linux/rbtree.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/list.h>
#include <linux/hashtable.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <net/sock.h>
#include <net/ip.h>
#include <net/tcp.h>
#include <net/inet_hashtables.h>
#include <net/inet6_hashtables.h>
#include <linux/millet.h>

#define UID_HASH_BITS	6
#define MAX_BLACK_REC	10

struct uid_table {
	spinlock_t lock;
	DECLARE_HASHTABLE(head, UID_HASH_BITS);
};

struct uid_entry {
	uid_t uid;
	struct hlist_node node;
};

#define UID_TABLE_INIT(name) { .lock = __SPIN_LOCK_UNLOCKED(name.lock) }

/* uids whose incoming packets are reported */
static struct uid_table uid_rec = UID_TABLE_INIT(uid_rec);
/* uids that may wake a frozen app, or be woken by anybody */
static struct uid_table core_uid_rec = UID_TABLE_INIT(core_uid_rec);
/* system pids/uids that may not wake a frozen app */
static atomic_t core_black_pid_rec[MAX_BLACK_REC];
static atomic_t core_black_uid_rec[MAX_BLACK_REC];

/*
 * Freeze-binder protocol of HyperOS 4. User space enables it with a
 * handshake, new_proto=N makes the kernel ignore that handshake.
 */
static bool freezebinder_enable;
module_param(freezebinder_enable, bool, 0444);
static bool new_proto = true;
module_param(new_proto, bool, 0644);

bool millet_freezebinder_on(void)
{
	return READ_ONCE(freezebinder_enable) && READ_ONCE(new_proto);
}

static struct uid_entry *uid_table_get(struct uid_table *t, uid_t uid)
{
	struct uid_entry *e;

	hash_for_each_possible(t->head, e, node, uid)
		if (e->uid == uid)
			return e;
	return NULL;
}

static void uid_table_add(struct uid_table *t, uid_t uid)
{
	struct uid_entry *e;
	unsigned long flags;

	if (!uid)
		return;
	e = kmalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return;
	e->uid = uid;

	spin_lock_irqsave(&t->lock, flags);
	if (!uid_table_get(t, uid)) {
		hash_add(t->head, &e->node, uid);
		e = NULL;
	}
	spin_unlock_irqrestore(&t->lock, flags);
	kfree(e);
}

static bool uid_table_del(struct uid_table *t, uid_t uid)
{
	struct uid_entry *e;
	unsigned long flags;

	spin_lock_irqsave(&t->lock, flags);
	e = uid_table_get(t, uid);
	if (e)
		hash_del(&e->node);
	spin_unlock_irqrestore(&t->lock, flags);
	kfree(e);
	return e != NULL;
}

static bool uid_table_has(struct uid_table *t, uid_t uid)
{
	unsigned long flags;
	bool found;

	spin_lock_irqsave(&t->lock, flags);
	found = uid_table_get(t, uid) != NULL;
	spin_unlock_irqrestore(&t->lock, flags);
	return found;
}

static void uid_table_clear(struct uid_table *t)
{
	struct uid_entry *e;
	struct hlist_node *tmp;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&t->lock, flags);
	hash_for_each_safe(t->head, i, tmp, e, node) {
		hash_del(&e->node);
		kfree(e);
	}
	spin_unlock_irqrestore(&t->lock, flags);
}

static void uid_table_show(struct seq_file *m, struct uid_table *t)
{
	struct uid_entry *e;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&t->lock, flags);
	hash_for_each(t->head, i, e, node)
		seq_printf(m, "%d,", e->uid);
	spin_unlock_irqrestore(&t->lock, flags);
}

/* The arrays are only written under the netlink receive mutex. */
static bool black_has(atomic_t *rec, int id)
{
	int i;

	for (i = 0; i < MAX_BLACK_REC; i++)
		if (atomic_read(&rec[i]) == id)
			return true;
	return false;
}

static void black_add(atomic_t *rec, int id)
{
	int i;

	if (id <= 0 || black_has(rec, id))
		return;
	for (i = 0; i < MAX_BLACK_REC; i++) {
		if (!atomic_read(&rec[i])) {
			atomic_set(&rec[i], id);
			return;
		}
	}
	pr_err("%s : add id:%d failed (full)!\n", __func__, id);
}

static void black_del(atomic_t *rec, int id)
{
	int i;

	for (i = 0; i < MAX_BLACK_REC; i++)
		if (id && atomic_read(&rec[i]) == id)
			atomic_set(&rec[i], 0);
}

static void black_show(struct seq_file *m, atomic_t *rec)
{
	int i, id;

	for (i = 0; i < MAX_BLACK_REC; i++) {
		id = atomic_read(&rec[i]);
		if (id)
			seq_printf(m, "%d,", id);
	}
}

void millet_pkg_stat_show(struct seq_file *m)
{
	seq_printf(m, "freezebinder_enable: %d\ncore_uid_rec:",
		   millet_freezebinder_on());
	uid_table_show(m, &core_uid_rec);
	seq_puts(m, "\nuid_rec:");
	uid_table_show(m, &uid_rec);
	seq_puts(m, "\ncore_black_pid_rec:");
	black_show(m, core_black_pid_rec);
	seq_puts(m, "\ncore_black_uid_rec:");
	black_show(m, core_black_uid_rec);
	seq_puts(m, "\n");
}

/**
 * find_and_clear_piduid() - may @src wake the frozen app @dstuid by binder?
 * @srcuid:	uid of the caller
 * @src:	calling task (the thread group leader binder keeps in proc->tsk)
 * @dstuid:	uid of the frozen target
 *
 * Apps may only do so when either side is on the core list; system callers
 * may unless their pid or uid is black-listed.
 */
int find_and_clear_piduid(uid_t srcuid, struct task_struct *src, uid_t dstuid)
{
	uid_t appid = srcuid % 100000;

	if (!srcuid || !millet_freezebinder_on())
		return 1;
	if (uid_table_has(&core_uid_rec, dstuid))
		return 1;
	if (black_has(core_black_pid_rec, src->pid))
		return 0;
	if (appid >= frozen_uid_min)
		return uid_table_has(&core_uid_rec, srcuid);
	return !black_has(core_black_uid_rec, appid);
}

static int pkg_sendmsg(struct task_struct *tsk, struct millet_data *data,
		       struct millet_sock *sk)
{
	int ret = RET_OK;

	if (!sk || !data || !tsk) {
		pr_err("%s input invalid\n", __func__);
		return RET_ERR;
	}

	data->msg_type = MSG_TO_USER;
	data->owner = PKG_TYPE;
	data->uid = data->mod.k_priv.pkg.pkg_owner;
	ret = millet_sendto_user(tsk, data, sk);

	return ret;
}

static void pkg_set_freezebinder(bool on)
{
	struct millet_data data;

	if (on && !READ_ONCE(new_proto))
		return;

	WRITE_ONCE(freezebinder_enable, on);
	pr_info("freezebinder_enable=%d\n", on);
	if (!on)
		return;

	/* The echo tells user space that this kernel knows the protocol. */
	memset(&data, 0, sizeof(data));
	data.mod.k_priv.pkg.pkg_owner = MAGIC_FREEZE_BINDER;
	if (millet_sendmsg(PKG_TYPE, current, &data) < 0)
		pr_err("%s : up report failed!\n", __func__);
}

static void pkg_recv_hook(void *data, unsigned int len)
{
	struct millet_userconf *payload = (struct millet_userconf *)data;
	int uid = payload->mod.u_priv.pkg.uid;

	switch (payload->mod.u_priv.pkg.cmd) {
	case ADD_UID:
		uid_table_add(&uid_rec, uid);
		break;
	case DEL_UID:
		uid_table_del(&uid_rec, uid);
		break;
	case CLEAR_ALL_UID:
		uid_table_clear(&uid_rec);
		break;
	case ADD_CORE_UID:
		if (uid == MAGIC_FREEZE_BINDER)
			pkg_set_freezebinder(true);
		else
			uid_table_add(&core_uid_rec, uid);
		break;
	case DEL_CORE_UID:
		if (uid == MAGIC_FREEZE_BINDER)
			pkg_set_freezebinder(false);
		else
			uid_table_del(&core_uid_rec, uid);
		break;
	case ADD_CORE_BLACK_PID:
		black_add(core_black_pid_rec, uid);
		break;
	case DEL_CORE_BLACK_PID:
		black_del(core_black_pid_rec, uid);
		break;
	case ADD_CORE_BLACK_UID:
		black_add(core_black_uid_rec, uid);
		break;
	case DEL_CORE_BLACK_UID:
		black_del(core_black_uid_rec, uid);
		break;
	default:
		break;
	}
}

static void pkg_init_millet(struct millet_sock *sk)
{
	if (sk)
		sk->mod[PKG_TYPE].monitor = PKG_TYPE;
}

static uid_t __sock_i_uid(struct sock *sk)
{
	uid_t uid;

	if (sk) {
		read_lock_bh(&sk->sk_callback_lock);
		uid = sk->sk_socket ? SOCK_INODE(sk->sk_socket)->i_uid.val : 0;
		read_unlock_bh(&sk->sk_callback_lock);
		return uid;
	}

	return 0;
}

static unsigned int pkg_ip4_in(void *priv, struct sk_buff *skb,
			       const struct nf_hook_state *state)
{
	struct sock *sk;
	struct millet_data data;
	uid_t uid;
	int found;
	int protocol;

	protocol = ip_hdr(skb)->protocol;
	if (protocol != IPPROTO_TCP)
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (sk == NULL || !sk_fullsock(sk))
		return NF_ACCEPT;

	uid = __sock_i_uid(sk);
	if (uid < UID_MIN_VALUE)
		return NF_ACCEPT;

	found = uid_table_del(&uid_rec, uid);
	if (!found)
		return NF_ACCEPT;
	memset(&data, 0, sizeof(data));
	data.mod.k_priv.pkg.owner_pid = 0;
	data.mod.k_priv.pkg.pkg_owner = (int)uid;
	if (millet_sendmsg(PKG_TYPE, current, &data) < 0)
		pr_err("%s : up report failed!\n", __func__);

	return NF_ACCEPT;
}

static unsigned int pkg_ip6_in(void *priv, struct sk_buff *skb,
			       const struct nf_hook_state *state)
{
	struct sock *sk;
	struct millet_data data;
	unsigned int thoff = 0;
	unsigned short frag_off = 0;
	int protohdr;
	uid_t uid;
	int found;

	protohdr = ipv6_find_hdr(skb, &thoff, -1, &frag_off, NULL);
	if (protohdr != IPPROTO_TCP)
		return NF_ACCEPT;

	sk = skb_to_full_sk(skb);
	if (sk == NULL || !sk_fullsock(sk))
		return NF_ACCEPT;

	uid = __sock_i_uid(sk);
	if (uid < UID_MIN_VALUE)
		return NF_ACCEPT;

	found = uid_table_del(&uid_rec, uid);
	if (!found)
		return NF_ACCEPT;

	memset(&data, 0, sizeof(data));
	data.mod.k_priv.pkg.owner_pid = 0;
	data.mod.k_priv.pkg.pkg_owner = (int)uid;
	if (millet_sendmsg(PKG_TYPE, current, &data) < 0)
		pr_err("%s : up report failed!\n", __func__);

	return NF_ACCEPT;
}

static inline unsigned int pkg_ip4_out(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	return NF_ACCEPT;
}

static inline unsigned int pkg_ip6_out(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	return NF_ACCEPT;
}

static struct nf_hook_ops pkg_nf_ops[] = {

	{
		.hook = pkg_ip4_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_SELINUX_LAST + 1,
	},
	{
		.hook = pkg_ip6_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_SELINUX_LAST + 1,
	},

	{
		.hook = pkg_ip4_out,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_SELINUX_LAST + 1,
	},
	{
		.hook = pkg_ip6_out,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = NF_IP6_PRI_SELINUX_LAST + 1,
	},

};

static int __init millet_pkg_init(void)
{
	int ret;
	struct net *net = &init_net;

	ret = nf_register_net_hooks(net, pkg_nf_ops, ARRAY_SIZE(pkg_nf_ops));
	if (ret < 0) {
		pr_err("nf_register_hooks(millet hooks) error\n");
		return RET_ERR;
	}
	pr_err("nf_register_hooks(millet hooks) success\n");
	register_millet_hook(PKG_TYPE, pkg_recv_hook, pkg_sendmsg,
			     pkg_init_millet);
	return RET_OK;
}

static void __exit millet_pkg_exit(void)
{
	struct net *net = &init_net;

	unregister_millet_hook(PKG_TYPE);
	nf_unregister_net_hooks(net, pkg_nf_ops, ARRAY_SIZE(pkg_nf_ops));
}

module_init(millet_pkg_init);
module_exit(millet_pkg_exit);

MODULE_LICENSE("GPL");
