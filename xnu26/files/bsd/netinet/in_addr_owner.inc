static void
in_ifaddr_attach(struct ifnet *ifp, struct in_ifaddr *ia, bool initializing)
{
	ifnet_lock_exclusive(ifp);
	struct ifaddr *ifa = &ia->ia_ifa;
	IFA_LOCK(ifa);
	IA_HASH_INIT(ia);
	ifa->ifa_addr = SA(&ia->ia_addr);
	ifa->ifa_dstaddr = SA(&ia->ia_dstaddr);
	ifa->ifa_netmask = SA(&ia->ia_sockmask);
	ia->ia_sockmask.sin_len = offsetof(struct sockaddr_in, sin_zero);
	if (ifp->if_flags & IFF_BROADCAST) {
		ia->ia_broadaddr.sin_len = sizeof(ia->ia_addr);
		ia->ia_broadaddr.sin_family = AF_INET;
	}
	ia->ia_ifp = ifp;
	if (!(ifp->if_flags & IFF_LOOPBACK)) {
		in_interfaces++;
	}
	/* if_attach_ifa() holds a reference for ifa_link */
	if_attach_ifa(ifp, ifa);
	/*
	 * If we have to go through in_ifinit(), make sure
	 * to avoid installing route(s) based on this address
	 * via PFC_IFUP event, before the link resolver (ARP)
	 * initializes it.
	 */
	if (initializing) {
		ifa->ifa_debug |= IFD_NOTREADY;
	}
	IFA_UNLOCK(ifa);
	ifnet_lock_done(ifp);
	lck_rw_lock_exclusive(&in_ifaddr_rwlock);
	/* Hold a reference for ia_link */
	ifa_addref(ifa);
	TAILQ_INSERT_TAIL(&in_ifaddrhead, ia, ia_link);
	lck_rw_done(&in_ifaddr_rwlock);
	/* discard error */
	(void) in_domifattach(ifp);
}

/* Returns with the interface lock held for the caller's multicast check. */
static void
in_ifaddr_unlink(struct ifnet *ifp, struct in_ifaddr *ia)
{
	struct ifaddr *ifa = &ia->ia_ifa;

	if (ia->ia_kernel_owned) {
		lck_mtx_lock(rnh_lock);
		if (ia->ia_owned_route != NULL) {
			rt_ifaddr_host_remove_locked(ifa, ia->ia_owned_route);
			ia->ia_owned_route = NULL;
		}
		lck_mtx_unlock(rnh_lock);
	}
	lck_rw_lock_exclusive(&in_ifaddr_rwlock);
	/* Release ia_link reference */
	ifa_remref(ifa);
	TAILQ_REMOVE(&in_ifaddrhead, ia, ia_link);
	IFA_LOCK(ifa);
	if (IA_IS_HASHED(ia)) {
		in_iahash_remove(ia);
	}
	IFA_UNLOCK(ifa);
	lck_rw_done(&in_ifaddr_rwlock);

	/*
	 * in_ifscrub kills the interface route.
	 */
	in_ifscrub(ifp, ia, 0);
	ifnet_lock_exclusive(ifp);
	IFA_LOCK(ifa);
	/* if_detach_ifa() releases ifa_link reference */
	if_detach_ifa(ifp, ifa);
	/* Our reference to this address is dropped at the bottom */
	IFA_UNLOCK(ifa);
}

static bool
in_ifaddr_claim_locked(struct in_ifaddr *ia, in_addr_t address, struct in_ifaddr *__single *displaced)
{
	struct in_ifaddr *other;

	LCK_RW_ASSERT(&in_ifaddr_rwlock, LCK_RW_ASSERT_EXCLUSIVE);
	*displaced = NULL;
	TAILQ_FOREACH(other, INADDR_HASH(address), ia_hash) {
		if (other == ia || (!ia->ia_kernel_owned && !other->ia_kernel_owned)) {
			continue;
		}
		IFA_LOCK(&other->ia_ifa);
		if (other->ia_addr.sin_addr.s_addr == address) {
			if (!ia->ia_kernel_owned) {
				/* Unpublish first so an initializing test address cannot outlive this claim. */
				ifa_addref(&other->ia_ifa);
				in_iahash_remove(other);
				*displaced = other;
			}
			IFA_UNLOCK(&other->ia_ifa);
			return !ia->ia_kernel_owned;
		}
		IFA_UNLOCK(&other->ia_ifa);
	}
	return true;
}

static void
in_ifaddr_retire_displaced(struct in_ifaddr *displaced)
{
	if (displaced != NULL) {
		/* An address still being initialized observes the lost hash membership. */
		(void) in_ifaddr_remove_owned(displaced);
		ifa_remref(&displaced->ia_ifa);
	}
}

int
in_ifaddr_create_owned(struct ifnet *ifp, struct in_addr address, struct in_ifaddr **out)
{
	struct in_ifaddr *ia;
	struct in_aliasreq request = {
		.ifra_addr = { .sin_family = AF_INET, .sin_len = sizeof(struct sockaddr_in), .sin_addr = address },
		.ifra_mask = { .sin_family = AF_INET, .sin_len = sizeof(struct sockaddr_in),
		    .sin_addr = { .s_addr = INADDR_BROADCAST } },
	};

	*out = NULL;
	if (address.s_addr == INADDR_ANY || address.s_addr == INADDR_BROADCAST ||
	    IN_MULTICAST(ntohl(address.s_addr))) {
		return EINVAL;
	}
	if (!ifnet_get_ioref(ifp)) {
		return ENXIO;
	}
	if ((ifp->if_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0) {
		ifnet_decr_iorefcnt(ifp);
		return EINVAL;
	}
	ia = in_ifaddr_alloc();
	if (ia == NULL) {
		ifnet_decr_iorefcnt(ifp);
		return ENOBUFS;
	}
	ifnet_reference(ifp);
	ia->ia_kernel_owned = true;
	in_ifaddr_attach(ifp, ia, true);
	int error = inctl_ifaddr(ifp, ia, SIOCAIFADDR, (struct ifreq *)(void *)&request);
	if (error != 0) {
		in_ifaddr_unlink(ifp, ia);
		ifnet_lock_done(ifp);
	} else {
		IFA_LOCK(&ia->ia_ifa);
		bool claimed = IA_IS_HASHED(ia);
		ia->ia_ifa.ifa_debug &= ~IFD_NOTREADY;
		IFA_UNLOCK(&ia->ia_ifa);
		if (claimed) {
			*out = ia;
		} else {
			(void) in_ifaddr_remove_owned(ia);
			error = EADDRINUSE;
		}
	}
	if (error != 0) {
		ifa_remref(&ia->ia_ifa);
	}
	ifnet_decr_iorefcnt(ifp);
	return error;
}

int
in_ifaddr_add_owned_host_route(struct in_ifaddr *ia, struct in_addr destination)
{
	struct ifaddr *ifa = &ia->ia_ifa;
	struct sockaddr_in target = {
		.sin_family = AF_INET, .sin_len = sizeof(struct sockaddr_in), .sin_addr = destination,
	};
	int error;

	if (!ia->ia_kernel_owned || destination.s_addr == INADDR_ANY ||
	    destination.s_addr == INADDR_BROADCAST || IN_MULTICAST(ntohl(destination.s_addr))) {
		return EINVAL;
	}

	if (!ifnet_get_ioref(ia->ia_ifp)) {
		return ENXIO;
	}

	lck_mtx_lock(rnh_lock);
	IFA_LOCK(ifa);
	bool ready = IA_IS_HASHED(ia) && (ifa->ifa_debug & (IFD_ATTACHED | IFD_NOTREADY | IFD_DETACHING)) == IFD_ATTACHED;
	bool is_local = destination.s_addr == ia->ia_addr.sin_addr.s_addr;
	IFA_UNLOCK(ifa);
	if (!ready) {
		error = EADDRNOTAVAIL;
	} else if (is_local) {
		error = EINVAL;
	} else if (ia->ia_owned_route != NULL) {
		error = EALREADY;
	} else {
		error = rt_ifaddr_host_add_locked(ifa, &target, &ia->ia_owned_route);
	}
	lck_mtx_unlock(rnh_lock);
	ifnet_decr_iorefcnt(ia->ia_ifp);
	return error;
}

static int
in_ifaddr_begin_delete(struct in_ifaddr *ia)
{
	struct ifaddr *ifa = &ia->ia_ifa;
	int error = 0;

	IFA_LOCK(ifa);
	while (ifa->ifa_debug & IFD_DETACHING) {
		ifa->ifa_del_waiters++;
		(void) msleep(ifa->ifa_del_wc, &ifa->ifa_lock, (PZERO - 1), __func__, NULL);
	}
	if ((ifa->ifa_debug & IFD_ATTACHED) == 0) {
		error = EADDRNOTAVAIL;
	} else if (ia->ia_kernel_owned && (ifa->ifa_debug & IFD_NOTREADY)) {
		error = EBUSY;
	} else {
		ifa->ifa_debug |= IFD_DETACHING;
	}
	IFA_UNLOCK(ifa);
	return error;
}

static void
in_ifaddr_end_delete(struct in_ifaddr *ia)
{
	struct ifaddr *ifa = &ia->ia_ifa;

	IFA_LOCK(ifa);
	ifa->ifa_debug &= ~IFD_DETACHING;
	if (ifa->ifa_del_waiters != 0) {
		ifa->ifa_del_waiters = 0;
		wakeup(ifa->ifa_del_wc);
	}
	IFA_UNLOCK(ifa);
}

int
in_ifaddr_remove_owned(struct in_ifaddr *ia)
{
	if (!ia->ia_kernel_owned) {
		return EINVAL;
	}
	int error = in_ifaddr_begin_delete(ia);
	if (error == 0) {
		error = inctl_ifaddr(ia->ia_ifp, ia, SIOCDIFADDR, NULL);
		in_ifaddr_end_delete(ia);
	}
	return error;
}
