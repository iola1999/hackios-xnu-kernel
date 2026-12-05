/* INIT_IMAGE reports the accepted PAS ID, or UINT32_MAX if ownership is unconfirmed. */
bool
annibale_load_mdt_image(const char *prefix, uint32_t pas_id, uint32_t alt_pas_id,
    uint64_t mem_phys, uint64_t region_size, uint32_t *initialized_pas_out)
{
	char mdt_name[32];
	uint64_t mdt_sz = 0, mdt_alloc_sz, res1 = 0, highest_off = 0;
	bool ok = false, reloc = false, terminal;
	bool ipa_gsi = pas_id == IPA_PAS_ID;
	uint8_t *mdt_buf;
	uint32_t phnum, lowest = ~0u, base_paddr, active_pas = pas_id;
	int64_t rc;

	if (alt_pas_id == IPA_PAS_ID || ipa_gsi != (strcmp(prefix, "ipa_fws") == 0) ||
	    (ipa_gsi && (alt_pas_id != 0 || mem_phys != IPA_GSI_MEM_PHYS || region_size != IPA_GSI_MEM_SIZE))) {
		return false;
	}
	snprintf(mdt_name, sizeof(mdt_name), "%s.mdt", prefix);
	mdt_buf = annibale_read_fw_file(mdt_name, &mdt_sz, &mdt_alloc_sz);
	if (mdt_buf == NULL || mdt_sz < 52 || mdt_sz > IPA_TZ_HDR_SLOT_SZ) {
		printf("annibale-ipa: %s invalid mdt (buf=%p sz=%llu)\n", mdt_name, (const void *)mdt_buf, mdt_sz);
		goto out;
	}
	phnum = mdt_buf[44] | ((uint32_t)mdt_buf[45] << 8);
	if (memcmp(mdt_buf, "\177ELF\1", 5) != 0 || phnum < 2 || phnum > 128 || 52 + phnum * 32 > mdt_sz) {
		printf("annibale-ipa: %s bad ELF header (phnum=%u sz=%llu)\n", mdt_name, phnum, mdt_sz);
		goto out;
	}
	for (uint32_t i = 0; i < phnum; i++) {
		struct ipa_elf32_phdr ph;
		memcpy(&ph, mdt_buf + 52 + i * 32, sizeof(ph));
		if (ph.type != 1 || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0) {
			continue;
		}
		if ((ph.flags & (1u << 27)) != 0) {
			reloc = true;
		}
		if (ph.paddr < lowest) {
			lowest = ph.paddr;
		}
	}
	if (lowest == ~0u) {
		printf("annibale-ipa: %s has no loadable segments\n", mdt_name);
		goto out;
	}
	if (ipa_gsi && (!reloc || (lowest & 0xfffu) != 0)) {
		goto out;
	}
	base_paddr = reloc ? lowest : (uint32_t)mem_phys;
	for (uint32_t i = 0; i < phnum; i++) {
		struct ipa_elf32_phdr ph;
		uint64_t end_off;

		memcpy(&ph, mdt_buf + 52 + i * 32, sizeof(ph));
		if (ph.type != 1 || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0) {
			continue;
		}
		if (ph.paddr < base_paddr || ph.filesz > ph.memsz ||
		    (uint64_t)(ph.paddr - base_paddr) + ph.memsz > region_size) {
			printf("annibale-ipa: %s seg %u out of range (paddr=%#x base=%#x filesz=%#x memsz=%#x)\n",
			    mdt_name, i, ph.paddr, base_paddr, ph.filesz, ph.memsz);
			goto out;
		}
		end_off = (uint64_t)(ph.paddr - base_paddr) + ph.memsz;
		if (end_off > highest_off) {
			highest_off = end_off;
		}
	}
	uint64_t span = (highest_off + 0xfffULL) & ~0xfffULL;
	if (span == 0 || span > region_size) {
		printf("annibale-ipa: %s bad span (%#llx vs region %#llx)\n", mdt_name, span, region_size);
		goto out;
	}
	uint64_t setup_size = region_size;
	if (reloc) {
		/* Round the ELF physical end before subtracting the relocation base. */
		uint64_t end = ((uint64_t)base_paddr + highest_off + 0xfffULL) & ~0xfffULL;
		uint64_t image_span = end - base_paddr;
		if (image_span > region_size) {
			printf("annibale-ipa: %s PAS span exceeds region (%#llx vs %#llx)\n",
			    mdt_name, image_span, region_size);
			goto out;
		}
		/*
		 * Only the relocated GSI firmware is sized to its image span. MPSS and its DTB keep the
		 * full carveout: the modem firmware places heap and runtime data beyond the loaded ELF
		 * span, and PAS_MEM_SETUP must cover that tail as well. Sizing the modem
		 * setup to the image span left the heap tail uncovered and stalled USIM app init at DETECTED
		 * with the gateway unprovisioned, while MPSS still reached READY (P13 reg-rerun 28abbda2).
		 */
		if (ipa_gsi) {
			setup_size = image_span;
		}
		if (span > setup_size) {
			span = setup_size;
		}
	}
	if (!ipa_ensure_tz_hdr_pages()) {
		printf("annibale-ipa: %s tz hdr page alloc failed\n", mdt_name);
		goto out;
	}

	unsigned slot = (pas_id == 4u) ? 1u : 0u;
	vm_offset_t hdr_va = ipa_tz_hdr_va[slot];
	uint64_t hdr_pa = ipa_tz_hdr_pa[slot];

	bzero((void *)hdr_va, IPA_TZ_HDR_SLOT_SZ);
	memcpy((void *)hdr_va, mdt_buf, mdt_sz);
	for (uint32_t off = 0; off < IPA_TZ_HDR_SLOT_SZ; off += 64u) {
		uintptr_t line = (uintptr_t)hdr_va + off;
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);

	uint32_t hdr0 = 0;
	memcpy(&hdr0, mdt_buf, sizeof(hdr0));
	rc = pas_init_try(active_pas, hdr_pa, &res1, &terminal);
	if (terminal && (rc != 0 || res1 != 0) && alt_pas_id != 0) {
		printf("annibale-ipa: PAS_INIT_IMAGE(%s, pas=%u) returned %lld (%#llx)/%#llx hdr_pa=%#llx mdt_sz=%llu hdr0=%#x; retrying alt pas=%u\n",
		    prefix, active_pas, rc, (uint64_t)rc, res1, hdr_pa, mdt_sz, hdr0, alt_pas_id);
		active_pas = alt_pas_id;
		rc = pas_init_try(active_pas, hdr_pa, &res1, &terminal);
	}
	if (initialized_pas_out != NULL && !terminal) {
		*initialized_pas_out = UINT32_MAX;
	}
	if (rc != 0 || res1 != 0) {
		printf("annibale-ipa: PAS_INIT_IMAGE(%s, pas=%u) returned %lld (%#llx)/%#llx hdr_pa=%#llx mdt_sz=%llu hdr0=%#x\n",
		    prefix, active_pas, rc, (uint64_t)rc, res1, hdr_pa, mdt_sz, hdr0);
		goto out;
	}
	if (initialized_pas_out != NULL) {
		*initialized_pas_out = active_pas;
	}
	printf("annibale-ipa: PAS_INIT_IMAGE(%s, pas=%u) ok hdr_pa=%#llx mdt_sz=%llu\n",
	    prefix, active_pas, hdr_pa, mdt_sz);
	rc = annibale_tz_smc(SCM_PAS_MEM_SETUP, 3u, active_pas, mem_phys, setup_size, 0, &res1, ipa_gsi ? NULL : &terminal);
	if (rc != 0 || res1 != 0) {
		if (initialized_pas_out != NULL && !terminal) {
			*initialized_pas_out = UINT32_MAX;
		}
		printf("annibale-ipa: PAS_MEM_SETUP(%s, pas=%u) returned %lld (%#llx)/%#llx\n",
		    prefix, active_pas, rc, (uint64_t)rc, res1);
		goto out;
	}
	printf("annibale-ipa: PAS_MEM_SETUP(%s, pas=%u) ok phys=%#llx sz=%#llx span=%#llx\n",
	    prefix, active_pas, mem_phys, setup_size, span);
	/* Map each segment and zeroing pass as bounded page-aligned windows to avoid multi-hundred-MiB kmem_alloc. */
	for (uint32_t i = 0; i < phnum; i++) {
		struct ipa_elf32_phdr ph;
		char seg_name[32];
		uint64_t seg_sz = 0;
		bool seg_free = false;
		uint8_t *seg_buf;
		uint32_t rel_off;

		memcpy(&ph, mdt_buf + 52 + i * 32, sizeof(ph));
		if (ph.type != 1 || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0) {
			continue;
		}
		rel_off = ph.paddr - base_paddr;
		if (ph.filesz > 0) {
			snprintf(seg_name, sizeof(seg_name), "%s.b%02u", prefix, i);
			seg_buf = annibale_read_fw_override(seg_name, &seg_sz, &seg_free);
			if (seg_buf != NULL) {
				bool copied;

				if (seg_sz != ph.filesz) {
					printf("annibale-ipa: %s seg %s size mismatch (%llu != %u)\n",
					    mdt_name, seg_name, seg_sz, ph.filesz);
					if (seg_free) {
						kfree_data(seg_buf, seg_sz);
					}
					goto out;
				}
				copied = ipa_carveout_copy(mem_phys + rel_off, seg_buf, ph.filesz);
				if (seg_free) {
					kfree_data(seg_buf, seg_sz);
				}
				if (!copied) {
					printf("annibale-ipa: %s seg %s map failed (phys=%#llx sz=%#x)\n",
					    mdt_name, seg_name, mem_phys + rel_off, ph.filesz);
					goto out;
				}
			} else {
				vm_size_t seg_map_sz = 0;
				uint64_t seg_va_off = 0;
				vm_offset_t seg_va = ipa_carveout_map_range(mem_phys + rel_off,
				    ph.filesz, &seg_map_sz, &seg_va_off);
				bool read_ok;

				if (seg_va == 0) {
					printf("annibale-ipa: %s seg %s map failed (phys=%#llx sz=%#x)\n",
					    mdt_name, seg_name, mem_phys + rel_off, ph.filesz);
					goto out;
				}
				read_ok = annibale_ufs_fat16_fw_read(seg_name, &seg_sz,
				    (volatile uint8_t *)(seg_va + seg_va_off), ph.filesz);
				__builtin_arm_dsb(0xf);
				ml_io_unmap(seg_va, seg_map_sz);
				if (!read_ok || seg_sz != ph.filesz) {
					printf("annibale-ipa: %s seg %s read failed (got=%llu exp=%u)\n",
					    mdt_name, seg_name, seg_sz, ph.filesz);
					goto out;
				}
			}
		}
		if (ph.memsz > ph.filesz &&
		    !ipa_carveout_zero(mem_phys + rel_off + ph.filesz, ph.memsz - ph.filesz)) {
			printf("annibale-ipa: %s seg %u zero map failed (phys=%#llx sz=%#x)\n",
			    mdt_name, i, mem_phys + rel_off + ph.filesz, ph.memsz - ph.filesz);
			goto out;
		}
	}
	if (span > highest_off && !ipa_carveout_zero(mem_phys + highest_off, span - highest_off)) {
		printf("annibale-ipa: %s tail zero map failed (phys=%#llx sz=%#llx)\n",
		    mdt_name, mem_phys + highest_off, span - highest_off);
		goto out;
	}
	uint32_t w0 = 0, wlast = 0;
	if (span >= sizeof(w0)) {
		(void)ipa_carveout_read32(mem_phys, &w0);
	}
	if (highest_off >= 4u) {
		(void)ipa_carveout_read32(mem_phys + ((highest_off - 4u) & ~3ULL), &wlast);
	}
	printf("annibale-ipa: staged %s phys=%#llx span=%#llx highest=%#llx w0=%#x wlast=%#x\n",
	    prefix, mem_phys, span, highest_off, w0, wlast);
	ok = true;
out:
	if (mdt_alloc_sz != 0) {
		kfree_data(mdt_buf, mdt_alloc_sz);
	}
	return ok;
}
