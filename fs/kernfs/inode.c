// SPDX-License-Identifier: GPL-2.0-only
/*
 * fs/kernfs/inode.c - kernfs inode implementation
 *
 * Copyright (c) 2001-3 Patrick Mochel
 * Copyright (c) 2007 SUSE Linux Products GmbH
 * Copyright (c) 2007, 2013 Tejun Heo <tj@kernel.org>
 */

#include <linux/pagemap.h>
#include <linux/backing-dev.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/xattr.h>
#include <linux/security.h>

#include "kernfs-internal.h"

static const struct inode_operations kernfs_iops = {
	.permission	= kernfs_iop_permission,
	.setattr	= kernfs_iop_setattr,
	.getattr	= kernfs_iop_getattr,
	.listxattr	= kernfs_iop_listxattr,
};

/* Copy the times of @attrs.  Writers hold ia_time_lock. */
static void kernfs_iattrs_get_times(struct kernfs_iattrs *attrs,
				    struct timespec64 *atime,
				    struct timespec64 *mtime,
				    struct timespec64 *ctime)
{
	unsigned int seq;

	/*
	 * A copy taken while a writer was storing is thrown away by the
	 * retry, but KCSAN has still reported one of these reads.  Hence
	 * data_race().
	 */
	do {
		seq = read_seqbegin(&attrs->ia_time_lock);
		*atime = data_race(attrs->ia_atime);
		*mtime = data_race(attrs->ia_mtime);
		*ctime = data_race(attrs->ia_ctime);
	} while (read_seqretry(&attrs->ia_time_lock, seq));
}

static struct kernfs_iattrs *__kernfs_iattrs(struct kernfs_node *kn, bool alloc)
{
	struct kernfs_iattrs *ret __free(kfree) = NULL;
	struct kernfs_iattrs *attr;

	attr = READ_ONCE(kn->iattr);
	if (attr || !alloc)
		return attr;

	ret = kmem_cache_zalloc(kernfs_iattrs_cache, GFP_KERNEL);
	if (!ret)
		return NULL;

	INIT_LIST_HEAD_RCU(&ret->xattrs);
	/* assign default attributes */
	ret->ia_uid = GLOBAL_ROOT_UID;
	ret->ia_gid = GLOBAL_ROOT_GID;
	seqlock_init(&ret->ia_time_lock);

	simple_xattr_limits_init(&ret->xattr_limits);

	/*
	 * Publish with ia_time_lock held and set the times after.  An entry
	 * added or removed while @kn had no iattrs is then covered, and a
	 * writer that finds the new iattrs waits instead of being
	 * overwritten.
	 */
	write_seqlock(&ret->ia_time_lock);

	/* If someone raced us, recognize it. */
	if (!try_cmpxchg(&kn->iattr, &attr, ret)) {
		write_sequnlock(&ret->ia_time_lock);
		return READ_ONCE(kn->iattr);
	}

	ktime_get_real_ts64(&ret->ia_atime);
	ret->ia_mtime = ret->ia_atime;
	ret->ia_ctime = ret->ia_atime;
	write_sequnlock(&ret->ia_time_lock);

	return no_free_ptr(ret);
}

static struct kernfs_iattrs *kernfs_iattrs(struct kernfs_node *kn)
{
	return __kernfs_iattrs(kn, true);
}

static struct kernfs_iattrs *kernfs_iattrs_noalloc(struct kernfs_node *kn)
{
	return __kernfs_iattrs(kn, false);
}

static void kernfs_set_mode_owner(struct kernfs_node *kn,
				  struct kernfs_iattrs *attrs,
				  const struct iattr *iattr)
{
	unsigned int ia_valid = iattr->ia_valid;

	if (ia_valid & ATTR_UID)
		attrs->ia_uid = iattr->ia_uid;
	if (ia_valid & ATTR_GID)
		attrs->ia_gid = iattr->ia_gid;
	if (ia_valid & ATTR_MODE)
		kn->mode = iattr->ia_mode;
}

static void kernfs_set_times(struct kernfs_iattrs *attrs,
			     const struct iattr *iattr)
{
	unsigned int ia_valid = iattr->ia_valid;

	if (ia_valid & (ATTR_ATIME | ATTR_MTIME | ATTR_CTIME)) {
		write_seqlock(&attrs->ia_time_lock);
		if (ia_valid & ATTR_ATIME)
			attrs->ia_atime = iattr->ia_atime;
		if (ia_valid & ATTR_MTIME)
			attrs->ia_mtime = iattr->ia_mtime;
		if (ia_valid & ATTR_CTIME)
			attrs->ia_ctime = iattr->ia_ctime;
		write_sequnlock(&attrs->ia_time_lock);
	}
}

/* For a node which is not visible yet.  Nobody can be reading it. */
int __kernfs_setattr(struct kernfs_node *kn, const struct iattr *iattr)
{
	struct kernfs_iattrs *attrs;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	kernfs_set_mode_owner(kn, attrs, iattr);
	kernfs_set_times(attrs, iattr);
	return 0;
}

/*
 * For a visible node.  This is the only place where the mode and owner of
 * one change.  They change inside a write section of root->iattr_seq, so
 * that kernfs_read_mode_owner() sees all three as they were before the
 * change or as they are after it.  kernfs_iattr_rwsem serializes the
 * writers.
 *
 * Preemption is off in the write section so that a reader, which may be in
 * RCU walk, never has long to wait.  That is why the iattrs are allocated
 * before it and the times, which take a lock, are set after it.
 */
static int kernfs_setattr_locked(struct kernfs_node *kn,
				 const struct iattr *iattr)
{
	struct kernfs_root *root = kernfs_root(kn);
	struct kernfs_iattrs *attrs;

	lockdep_assert_held_write(&root->kernfs_iattr_rwsem);

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	preempt_disable();
	write_seqcount_begin(&root->iattr_seq);
	kernfs_set_mode_owner(kn, attrs, iattr);
	write_seqcount_end(&root->iattr_seq);
	preempt_enable();

	kernfs_set_times(attrs, iattr);
	return 0;
}

/**
 * kernfs_setattr - set iattr on a node
 * @kn: target node
 * @iattr: iattr to set
 *
 * Return: %0 on success, -errno on failure.
 */
int kernfs_setattr(struct kernfs_node *kn, const struct iattr *iattr)
{
	int ret;
	struct kernfs_root *root = kernfs_root(kn);

	down_write(&root->kernfs_iattr_rwsem);
	ret = kernfs_setattr_locked(kn, iattr);
	up_write(&root->kernfs_iattr_rwsem);
	return ret;
}

int kernfs_iop_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		       struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_root *root;
	int error;

	if (!kn)
		return -EINVAL;

	root = kernfs_root(kn);
	down_write(&root->kernfs_iattr_rwsem);
	error = setattr_prepare(&nop_mnt_idmap, dentry, iattr);
	if (error)
		goto out;

	error = kernfs_setattr_locked(kn, iattr);
	if (error)
		goto out;

	/* this ignores size changes */
	setattr_copy(&nop_mnt_idmap, inode, iattr);

out:
	up_write(&root->kernfs_iattr_rwsem);
	return error;
}

ssize_t kernfs_iop_listxattr(struct dentry *dentry, char *buf, size_t size)
{
	struct kernfs_node *kn = kernfs_dentry_node(dentry);
	struct kernfs_iattrs *attrs;

	attrs = kernfs_iattrs_noalloc(kn);

	return simple_xattr_list(d_inode(dentry), attrs ? &attrs->xattrs : NULL, buf, size);
}

static inline void set_default_inode_attr(struct inode *inode, umode_t mode)
{
	inode->i_mode = mode;
	simple_inode_init_ts(inode);
}

static inline void set_inode_attr(struct inode *inode,
				  struct kernfs_iattrs *attrs)
{
	/* WRITE_ONCE(): see kernfs_refresh_inode() */
	WRITE_ONCE(inode->i_uid, attrs->ia_uid);
	WRITE_ONCE(inode->i_gid, attrs->ia_gid);
}

/**
 * kernfs_dir_update_times - set a directory's ctime and mtime to now
 * @kn: the directory, kept alive by the caller
 *
 * Call after adding or removing an entry, with kernfs_rwsem held for
 * writing.  Does nothing if @kn has no iattrs yet.
 */
void kernfs_dir_update_times(struct kernfs_node *kn)
{
	struct kernfs_iattrs *attrs = kernfs_iattrs_noalloc(kn);

	lockdep_assert_held_write(&kernfs_root(kn)->kernfs_rwsem);

	if (!attrs)
		return;

	/* Read the clock under the lock, so updates store times in order. */
	write_seqlock(&attrs->ia_time_lock);
	ktime_get_real_ts64(&attrs->ia_ctime);
	attrs->ia_mtime = attrs->ia_ctime;
	write_sequnlock(&attrs->ia_time_lock);
}

/*
 * Get a directory's link count: its subdirectories plus two, or 0 once
 * its removal has started.  Return false for other nodes.
 */
static bool kernfs_dir_nlink(struct kernfs_node *kn, unsigned int *nlink)
{
	/* KERNFS_REMOVING can be set concurrently; read the flags once. */
	unsigned short flags = READ_ONCE(kn->flags);

	if ((flags & KERNFS_TYPE_MASK) != KERNFS_DIR)
		return false;
	*nlink = (flags & KERNFS_REMOVING) ? 0 :
		 READ_ONCE(kn->dir.subdirs) + 2;
	return true;
}

/*
 * Bring the inode's copies of the mode and owner up to date.  Other parts
 * of the VFS read them.  kernfs_iop_permission() does not: it decides from
 * the node.
 */
static void kernfs_refresh_inode(struct kernfs_node *kn, struct inode *inode)
{
	struct kernfs_iattrs *attrs;

	/*
	 * Callers hold kernfs_iattr_rwsem for reading, so two of them can
	 * store the same values to one inode at once, and
	 * kernfs_inode_current() reads these fields with no lock.  Hence
	 * WRITE_ONCE().
	 *
	 * kernfs_init_inode() does not hold the rwsem.  If a setattr races
	 * with it the new inode starts out stale, and is refreshed at its
	 * first ->permission() or ->getattr().
	 */
	WRITE_ONCE(inode->i_mode, kn->mode);
	attrs = kernfs_iattrs_noalloc(kn);
	if (attrs)
		/*
		 * kernfs_node has non-default attributes get them from
		 * persistent copy in kernfs_node.
		 */
		set_inode_attr(inode, attrs);
}

/*
 * Read the mode and owner of @kn as they were at one moment: never some
 * from before a chmod() or chown() and the rest from after it.
 *
 * This takes no lock and does not sleep, so it can be used in RCU walk.
 * @kn, its iattrs and @root are all freed by RCU.
 */
static void kernfs_read_mode_owner(struct kernfs_root *root,
				   struct kernfs_node *kn, umode_t *mode,
				   kuid_t *uid, kgid_t *gid)
{
	struct kernfs_iattrs *attrs;
	unsigned int seq;

	/*
	 * Whatever is read while kernfs_set_mode_owner() is storing is thrown
	 * away by the retry, but KCSAN has still reported these reads.  Hence
	 * data_race().
	 */
	do {
		seq = read_seqcount_begin(&root->iattr_seq);
		*mode = data_race(kn->mode);
		/* A node without iattrs is owned by root. */
		*uid = GLOBAL_ROOT_UID;
		*gid = GLOBAL_ROOT_GID;
		attrs = READ_ONCE(kn->iattr);
		if (attrs) {
			*uid = data_race(attrs->ia_uid);
			*gid = data_race(attrs->ia_gid);
		}
	} while (read_seqcount_retry(&root->iattr_seq, seq));
}

/*
 * Are the inode's copies of the mode and owner the ones passed in?
 *
 * The inode is read with no lock, while kernfs_refresh_inode() or
 * setattr_copy() may be storing to it, hence data_race().  A wrong answer
 * is harmless: a false "no" costs one trip through the slowpath, and a
 * false "yes" leaves the refresh to the next caller.  The caller does not
 * use the inode's copies for its own result.
 */
static bool kernfs_inode_current(struct inode *inode, umode_t mode,
				 kuid_t uid, kgid_t gid)
{
	return data_race(READ_ONCE(inode->i_mode)) == mode &&
	       data_race(READ_ONCE(inode->i_uid.val)) == __kuid_val(uid) &&
	       data_race(READ_ONCE(inode->i_gid.val)) == __kgid_val(gid);
}

int kernfs_iop_getattr(const struct mnt_idmap *idmap,
		       const struct path *path, struct kstat *stat,
		       u32 request_mask, unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_root *root = kernfs_root(kn);
	struct kernfs_iattrs *attrs;
	unsigned int nlink;
	umode_t mode;
	kuid_t uid;
	kgid_t gid;

	kernfs_read_mode_owner(root, kn, &mode, &uid, &gid);

	/* As in kernfs_iop_permission(): keep the inode's copies current. */
	if (unlikely(!kernfs_inode_current(inode, mode, uid, gid))) {
		down_read(&root->kernfs_iattr_rwsem);
		kernfs_refresh_inode(kn, inode);
		up_read(&root->kernfs_iattr_rwsem);
	}

	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);

	/*
	 * Report the mode and owner which were read from the node as a set.
	 * The inode's can be part way through a chown().
	 */
	stat->mode = mode;
	stat->uid = uid;
	stat->gid = gid;

	/*
	 * The inode's times and link count are not kept up to date.
	 * Report them from the node.
	 */
	attrs = kernfs_iattrs_noalloc(kn);
	if (attrs)
		kernfs_iattrs_get_times(attrs, &stat->atime, &stat->mtime,
					&stat->ctime);
	if (kernfs_dir_nlink(kn, &nlink))
		stat->nlink = nlink;

	return 0;
}

static void kernfs_init_inode(struct kernfs_node *kn, struct inode *inode)
{
	unsigned int nlink;

	kernfs_get(kn);
	inode->i_private = kn;
	inode->i_mapping->a_ops = &ram_aops;
	inode->i_op = &kernfs_iops;
	inode->i_generation = kernfs_gen(kn);

	set_default_inode_attr(inode, kn->mode);
	kernfs_refresh_inode(kn, inode);

	/* initialize inode according to type */
	switch (kernfs_type(kn)) {
	case KERNFS_DIR:
		/*
		 * The link count is set only here; getattr reports it from
		 * the node.  Holding kernfs_rwsem keeps this from racing
		 * with __kernfs_remove() clearing it.
		 */
		lockdep_assert_held(&kernfs_root(kn)->kernfs_rwsem);
		if (kernfs_dir_nlink(kn, &nlink))
			set_nlink(inode, nlink);
		inode->i_op = &kernfs_dir_iops;
		inode->i_fop = &kernfs_dir_fops;
		if (kn->flags & KERNFS_EMPTY_DIR)
			make_empty_dir_inode(inode);
		break;
	case KERNFS_FILE:
		inode->i_size = kn->attr.size;
		inode->i_fop = &kernfs_file_fops;
		break;
	case KERNFS_LINK:
		inode->i_op = &kernfs_symlink_iops;
		break;
	default:
		BUG();
	}

	unlock_new_inode(inode);
}

/**
 *	kernfs_get_inode - get inode for kernfs_node
 *	@sb: super block
 *	@kn: kernfs_node to allocate inode for
 *
 *	Get inode for @kn.  If such inode doesn't exist, a new inode is
 *	allocated and basics are initialized.  New inode is returned
 *	locked.
 *
 *	Locking:
 *	Kernel thread context (may sleep).  Not for directories: kernfs
 *	sets up their inodes itself, with kernfs_rwsem held.
 *
 *	Return:
 *	Pointer to allocated inode on success, %NULL on failure.
 */
struct inode *kernfs_get_inode(struct super_block *sb, struct kernfs_node *kn)
{
	struct inode *inode;

	inode = iget_locked(sb, kernfs_ino(kn));
	if (inode && (inode_state_read_once(inode) & I_NEW))
		kernfs_init_inode(kn, inode);

	return inode;
}

/*
 * The kernfs_node serves as both an inode and a directory entry for
 * kernfs.  To prevent the kernfs inode numbers from being freed
 * prematurely we take a reference to kernfs_node from the kernfs inode.  A
 * super_operations.evict_inode() implementation is needed to drop that
 * reference upon inode destruction.
 */
void kernfs_evict_inode(struct inode *inode)
{
	struct kernfs_node *kn = inode->i_private;

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	kernfs_put(kn);
}

/* capable_wrt_inode_uidgid() for an owner which is not read from an inode */
static bool kernfs_capable_wrt_owner(vfsuid_t vfsuid, vfsgid_t vfsgid, int cap)
{
	struct user_namespace *ns = current_user_ns();

	return ns_capable(ns, cap) && vfsuid_has_mapping(ns, vfsuid) &&
	       vfsgid_has_mapping(ns, vfsgid);
}

/*
 * kernfs_mode_permission - check access rights against a mode and an owner
 * @fs_userns:	user namespace of the filesystem, sb->s_user_ns
 * @mode:	file type and permission bits
 * @uid:	owner
 * @gid:	owning group
 * @mask:	right to check for, as for generic_permission()
 *
 * This is generic_permission() for a mode and an owner which are passed by
 * value instead of being read from an inode.  It makes the same checks, in
 * the same order, as generic_permission() makes for an inode which has no
 * POSIX ACL on a mount which is not idmapped.  kernfs has neither.  Keep
 * it the same as generic_permission().
 *
 * Nothing here blocks, so it can be used in RCU walk.
 *
 * Return: 0 if access is allowed, -EACCES if not.
 */
static int kernfs_mode_permission(struct user_namespace *fs_userns,
				  umode_t mode, kuid_t uid, kgid_t gid,
				  int mask)
{
	unsigned int bits = mode;
	int want = mask & 7;
	vfsuid_t vfsuid;
	vfsgid_t vfsgid;

	/*
	 * The mode bits, as in acl_permission_check().  Most checks end at
	 * this first test, so don't map the owner until it has failed.
	 */
	if (!(want * 0111 & ~bits))
		return 0;

	vfsuid = make_vfsuid(&nop_mnt_idmap, fs_userns, uid);
	vfsgid = make_vfsgid(&nop_mnt_idmap, fs_userns, gid);
	if (vfsuid_eq_kuid(vfsuid, current_fsuid()))
		bits >>= 6;
	else if ((want & (bits ^ (bits >> 3))) && vfsgid_in_group_p(vfsgid))
		bits >>= 3;

	if (!(want & ~bits))
		return 0;

	/* The mode bits refused.  Capabilities, as in generic_permission(). */
	if (S_ISDIR(mode)) {
		/* DACs are overridable for directories */
		if (!(mask & MAY_WRITE))
			if (kernfs_capable_wrt_owner(vfsuid, vfsgid,
						     CAP_DAC_READ_SEARCH))
				return 0;
		if (kernfs_capable_wrt_owner(vfsuid, vfsgid, CAP_DAC_OVERRIDE))
			return 0;
		return -EACCES;
	}

	/*
	 * Searching includes executable on directories, else just read.
	 */
	mask &= MAY_READ | MAY_WRITE | MAY_EXEC;
	if (mask == MAY_READ)
		if (kernfs_capable_wrt_owner(vfsuid, vfsgid,
					     CAP_DAC_READ_SEARCH))
			return 0;
	/*
	 * Read/write DACs are always overridable.
	 * Executable DACs are overridable when there is
	 * at least one exec bit set.
	 */
	if (!(mask & MAY_EXEC) || (mode & S_IXUGO))
		if (kernfs_capable_wrt_owner(vfsuid, vfsgid, CAP_DAC_OVERRIDE))
			return 0;

	return -EACCES;
}

/*
 * The mode and owner are read from the node, as a set, and the decision is
 * made from those values.  No kernfs lock is taken and this works in RCU
 * walk.
 *
 * The inode's copies are not used for the decision, but the rest of the
 * VFS reads them, so they are still brought up to date here if they are
 * stale.  That needs kernfs_iattr_rwsem, so leave RCU walk for it.  They
 * are only stale after a setattr which was not made through this inode.
 */
int kernfs_iop_permission(const struct mnt_idmap *idmap,
			  struct inode *inode, int mask)
{
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_root *root = kernfs_root(kn);
	umode_t mode;
	kuid_t uid;
	kgid_t gid;

	/*
	 * kernfs has no POSIX ACLs and kernfs_mode_permission() does not
	 * look for any.  If kernfs grows them, they must be checked here.
	 */
	WARN_ON_ONCE(IS_POSIXACL(inode));

	kernfs_read_mode_owner(root, kn, &mode, &uid, &gid);

	if (unlikely(!kernfs_inode_current(inode, mode, uid, gid))) {
		if (mask & MAY_NOT_BLOCK)
			return -ECHILD;

		down_read(&root->kernfs_iattr_rwsem);
		kernfs_refresh_inode(kn, inode);
		up_read(&root->kernfs_iattr_rwsem);
	}

	return kernfs_mode_permission(inode->i_sb->s_user_ns, mode, uid, gid,
				      mask);
}

int kernfs_xattr_get(struct kernfs_node *kn, const char *name,
		     void *value, size_t size)
{
	struct kernfs_iattrs *attrs = kernfs_iattrs_noalloc(kn);
	struct simple_xattr_cache *cache = &kernfs_root(kn)->xa_cache;

	if (!attrs)
		return -ENODATA;

	return simple_xattr_get(cache, &attrs->xattrs, name, value, size);
}

int kernfs_xattr_set(struct kernfs_node *kn, const char *name,
		     const void *value, size_t size, int flags)
{
	struct simple_xattr *old_xattr;
	struct kernfs_iattrs *attrs;
	struct simple_xattr_cache *cache = &kernfs_root(kn)->xa_cache;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	/*
	 * Protect xattr modifications with the hashed per-node mutex.
	 * Multiple superblocks (with different namespaces) can share the same
	 * kernfs_node, so inode locking alone is insufficient. The hashed mutex
	 * ensures serialization of concurrent xattr operations on the same node,
	 * including the lazy allocation of the xattrs structure itself.
	 */
	CLASS(kernfs_node_lock, lock)(kn);

	old_xattr = simple_xattr_set(cache, &attrs->xattrs, name, value, size, flags);
	if (IS_ERR(old_xattr))
		return PTR_ERR(old_xattr);

	simple_xattr_free_rcu(old_xattr);
	return 0;
}

static int kernfs_vfs_xattr_get(const struct xattr_handler *handler,
				struct dentry *unused, struct inode *inode,
				const char *suffix, void *value, size_t size)
{
	const char *name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;

	return kernfs_xattr_get(kn, name, value, size);
}

static int kernfs_vfs_xattr_set(const struct xattr_handler *handler,
				const struct mnt_idmap *idmap,
				struct dentry *unused, struct inode *inode,
				const char *suffix, const void *value,
				size_t size, int flags)
{
	const char *name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;

	return kernfs_xattr_set(kn, name, value, size, flags);
}

static int kernfs_vfs_user_xattr_set(const struct xattr_handler *handler,
				     const struct mnt_idmap *idmap,
				     struct dentry *unused, struct inode *inode,
				     const char *suffix, const void *value,
				     size_t size, int flags)
{
	const char *full_name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_iattrs *attrs;

	if (!(kernfs_root(kn)->flags & KERNFS_ROOT_SUPPORT_USER_XATTR))
		return -EOPNOTSUPP;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	/* See comment in kernfs_xattr_set() about locking. */
	CLASS(kernfs_node_lock, lock)(kn);

	return simple_xattr_set_limited(&kernfs_root(kn)->xa_cache,
					&attrs->xattrs, &attrs->xattr_limits,
					full_name, value, size, flags);
}

static const struct xattr_handler kernfs_trusted_xattr_handler = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_xattr_set,
};

static const struct xattr_handler kernfs_security_xattr_handler = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_xattr_set,
};

static const struct xattr_handler kernfs_user_xattr_handler = {
	.prefix = XATTR_USER_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_user_xattr_set,
};

const struct xattr_handler * const kernfs_xattr_handlers[] = {
	&kernfs_trusted_xattr_handler,
	&kernfs_security_xattr_handler,
	&kernfs_user_xattr_handler,
	NULL
};
