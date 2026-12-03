/*
 * Lookup an AF_INET/AF_INET6 scoped or non-scoped route depending on the
 * ifscope value passed in by the caller (IFSCOPE_NONE implies non-scoped).
 */
static struct radix_node *
node_lookup(struct sockaddr *dst, struct sockaddr *netmask,
    unsigned int ifscope)
{
	struct radix_node_head *rnh;
	struct radix_node *rn;
	struct sockaddr_storage ss, mask;
	int af = dst->sa_family;
	struct matchleaf_arg ma = { .ifscope = ifscope };
	rn_matchf_t *f = rn_match_ifscope;
	void *w = &ma;

	if (af != AF_INET && af != AF_INET6) {
		return NULL;
	}

	rnh = rt_tables[af];

	/*
	 * Transform dst into the internal routing table form,
	 * clearing out the scope ID field if ifscope isn't set.
	 */
	dst = sa_copy(dst, &ss, (ifscope == IFSCOPE_NONE) ? NULL : &ifscope);

	/* Transform netmask into the internal routing table form */
	if (netmask != NULL) {
		netmask = ma_copy(af, netmask, &mask, ifscope);
	}

	if (ifscope == IFSCOPE_NONE) {
		f = w = NULL;
	}

	rn = rnh->rnh_lookup_args(dst, netmask, rnh, f, w);
	if (rn != NULL && (rn->rn_flags & RNF_ROOT)) {
		rn = NULL;
	}

	return rn;
}

int
rt_ifaddr_host_add_locked(struct ifaddr *ifa, struct sockaddr_in *destination, struct rtentry *__single *out)
{
	unsigned int scope = ifa->ifa_ifp->if_index;
	struct radix_node *node;
	struct rtentry *__single route;

	LCK_MTX_ASSERT(rnh_lock, LCK_MTX_ASSERT_OWNED);
	*out = NULL;
	if (scope == IFSCOPE_NONE) {
		return ENXIO;
	}

	/* RTM_ADD can replace cloned and ARP host routes after a radix conflict. */
	node = node_lookup(SA(destination), NULL, scope);
	if (node != NULL) {
		route = RT(node);
		RT_LOCK(route);
		bool exists = (route->rt_flags & (RTF_HOST | RTF_IFSCOPE)) == (RTF_HOST | RTF_IFSCOPE) &&
		    SIN(rt_key(route))->sin_addr.s_addr == destination->sin_addr.s_addr &&
		    sin_get_ifscope(rt_key(route)) == scope;
		RT_UNLOCK(route);
		if (exists) {
			return EEXIST;
		}
	}
	struct sockaddr_dl gateway = {
		.sdl_len = sizeof(gateway),
		.sdl_family = AF_LINK,
		.sdl_index = (uint16_t)scope,
		.sdl_type = ifa->ifa_ifp->if_type,
	};
	int error = rtrequest_common_locked(RTM_ADD, SA(destination), SA(&gateway), NULL,
	    RTF_HOST | RTF_STATIC | RTF_IFSCOPE, out, scope, ifa);
	if (error != 0) {
		return error;
	}
	route = *out;
	RT_LOCK(route);
	bool resolves = (route->rt_flags & RTF_LLINFO) != 0 && route->rt_llinfo != NULL;
	if (resolves) {
		/* A zero expiry denotes a permanent neighbor and suppresses ARP requests. */
		rt_setexpire(route, MAX(net_uptime(), 1));
	}
	RT_UNLOCK(route);
	if (!resolves) {
		rt_ifaddr_host_remove_locked(ifa, route);
		*out = NULL;
		return EPROTONOSUPPORT;
	}
	return 0;
}

void
rt_ifaddr_host_remove_locked(struct ifaddr *ifa, struct rtentry *route)
{
	unsigned int scope;

	LCK_MTX_ASSERT(rnh_lock, LCK_MTX_ASSERT_OWNED);
	RT_LOCK(route);
	scope = sin_get_ifscope(rt_key(route));
	bool still_owned = route->rt_ifa == ifa && route->rt_ifp == ifa->ifa_ifp &&
	    (route->rt_flags & (RTF_UP | RTF_CONDEMNED | RTF_HOST | RTF_IFSCOPE)) ==
	    (RTF_UP | RTF_HOST | RTF_IFSCOPE) && scope != IFSCOPE_NONE;
	RT_UNLOCK(route);
	if (still_owned && node_lookup(rt_key(route), NULL, scope) == rt_node(route)) {
		(void) rtrequest_scoped_locked(RTM_DELETE, rt_key(route), NULL, NULL, RTF_HOST, NULL, scope);
	}
	rtfree_locked(route);
}
