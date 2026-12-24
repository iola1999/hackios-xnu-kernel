/* UIC commands for link diagnostics and returning the controller to UEFI. */

static bool
hc_uic_list_ready(bool hand_back)
{
	return (hand_back ? hc_list_is_ours() : hc_owns_list()) &&
	       hc_read(UFSHC_UTRLDBR) == 0 && hc_read(UFSHC_UTMRLDBR) == 0 &&
	       !(hc_read(UFSHC_IS) & IS_FATAL);
}

static int
hc_uic_command(uint32_t opcode, uint32_t *result, uint32_t *value, bool hand_back)
{
	uint32_t completion = UFSHC_IS_UCCS, status;

	if (opcode == UIC_HIBERN8_ENTER) {
		completion = UFSHC_IS_UHES;
	} else if (opcode == UIC_HIBERN8_EXIT) {
		completion = UFSHC_IS_UHXS;
	}
	uint32_t ack = completion | UFSHC_IS_UCCS;
	if (!hc_uic_list_ready(hand_back)) {
		return EBUSY;
	}
	hc_link_held = true;
	ufshc_intr_set_ah8_watch(false);
	uint64_t started = mach_absolute_time();
	uint32_t timeout = hand_back ? H8_HAND_BACK_US : UIC_TIMEOUT_US;
	while (!(hc_read(UFSHC_HCS) & HCS_UCRDY)) {
		if (hc_us_since(started) >= timeout) {
			return ETIMEDOUT;
		}
		if (hand_back) {
			__builtin_arm_yield();
		} else {
			IOSleep(1);
		}
	}
	if (!hc_uic_list_ready(hand_back)) {
		return EBUSY;
	}
	hc_write(UFSHC_IS, ack);
	if (hc_read(UFSHC_IS) & ack) {
		return EIO;
	}
	hc_write(UFSHC_UICCMDARG1, opcode == UIC_DME_GET ? MPHY_TX_FSM_STATE << 16 : 0); /* TX lane 0 */
	hc_write(UFSHC_UICCMDARG2, 0);
	hc_write(UFSHC_UICCMDARG3, 0);
	hc_write(UFSHC_UICCMD, opcode);
	started = mach_absolute_time();
	while (!((status = hc_read(UFSHC_IS)) & completion)) {
		if (status & IS_FATAL) {
			return EIO;
		}
		if (hc_us_since(started) >= timeout) {
			return ETIMEDOUT;
		}
		if (hand_back) {
			__builtin_arm_yield();
		} else {
			IOSleep(1);
		}
	}
	*result = (status & UFSHC_IS_UCCS) ? hc_read(UFSHC_UICCMDARG2) & 0xffu : 0;
	*value = opcode == UIC_DME_GET ? hc_read(UFSHC_UICCMDARG3) : HCS_UPMCRS(hc_read(UFSHC_HCS));
	hc_write(UFSHC_IS, ack);
	return (status & IS_FATAL) || (hc_read(UFSHC_IS) & ack) || *result != 0 ||
	    (opcode != UIC_DME_GET && *value != UIC_PWR_LOCAL) ? EIO : 0;
}

/* Called with submissions stopped and both doorbells empty. No sleeping at loader return. */
static bool
hc_end_auto_hibern8(void)
{
	uint32_t result = UINT32_MAX, state = UINT32_MAX;

	if (!hc_uic_list_ready(true)) {
		return false;
	}
	ufshc_intr_set_ah8_watch(false);
	hc_write(UFSHC_AHIT, 0);
	if (hc_read(UFSHC_AHIT) != 0 || hc_uic_command(UIC_DME_GET, &result, &state, true) != 0) {
		return false;
	}
	if (state == MPHY_TX_FSM_HIBERN8 &&
	    (hc_uic_command(UIC_HIBERN8_EXIT, &result, &state, true) != 0 ||
	    hc_uic_command(UIC_DME_GET, &result, &state, true) != 0)) {
		return false;
	}
	if (state != MPHY_TX_FSM_ACTIVE || !hc_uic_list_ready(true)) {
		return false;
	}
	hc_auto_h8_active = hc_link_held = false;
	return true;
}
