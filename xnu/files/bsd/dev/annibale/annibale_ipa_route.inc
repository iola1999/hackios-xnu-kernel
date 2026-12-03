int annibale_ipa_add_test_route(uint32_t, uint32_t, struct in_ifaddr **);
void annibale_ipa_remove_test_route(struct in_ifaddr *);

int
annibale_ipa_add_test_route(uint32_t ip, uint32_t destination, struct in_ifaddr **out)
{
	struct in_ifaddr *address = NULL;
	*out = NULL;
	if (ipa_ifp == NULL) {
		return ENXIO;
	}
	int error = in_ifaddr_create_owned(ipa_ifp, (struct in_addr){ .s_addr = htonl(ip) }, &address);
	if (error != 0) {
		return error;
	}
	error = in_ifaddr_add_owned_host_route(address, (struct in_addr){ .s_addr = destination });
	if (error != 0) {
		annibale_ipa_remove_test_route(address);
		return error;
	}
	*out = address;
	return 0;
}

void
annibale_ipa_remove_test_route(struct in_ifaddr *address)
{
	(void) in_ifaddr_remove_owned(address);
	ifa_remref(&address->ia_ifa);
}
