static size_t build_elf(uint8_t *out, uint16_t phnum, const struct ipa_elf32_phdr *phs) {
    memset(out, 0, 52 + phnum * 32);
    memcpy(out, "\177ELF\1", 5);
    out[44] = (uint8_t)(phnum & 0xff);
    out[45] = (uint8_t)(phnum >> 8);
    memcpy(out + 52, phs, phnum * 32);
    return 52 + phnum * 32;
}

static void test_pas_metadata(void) {
    const uint64_t phys = 0x9b080000ULL, size = 0x10000ULL;
    uint32_t initialized = 0;
    uint64_t res1 = 0;
    modem_boot_arg = 3u;
    mpss_stopping = false;
    smc_count = 0;
    reject_init_0x82 = true;
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(initialized == 0 && smc_count == 1 && modem_pas_metadata == MODEM_PAS_IDLE);
    reject_init_0x82 = false;

    /* An unfinished INIT owns the slot provisionally. A fallback must wait for
     * an exact rejection, and an unfinished fallback has the same rules. */
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        reject_init_pas = attempt == 1 ? 38u : 0u;
        resume_init_pas = attempt == 1 ? 37u : attempt == 0 ? 38u : 0u;
        unknown_init_pas = attempt == 2 ? 38u : 0u;
        smc_count = resume_count = 0;
        assert(!modem_pas_stage("modem", 38, 37, phys, size, &initialized));
        assert(initialized == UINT32_MAX && modem_pas_metadata == MODEM_PAS_HELD);
        assert(resume_count == (attempt == 2 ? 0u : 1999u));
        assert(smc_count == (attempt == 1 ? 2u : 1u));
        assert(!modem_pas_stage("modem", 38, 37, phys, size, &initialized));
        assert(!annibale_modem_return_quiesce() && smc_count == (attempt == 1 ? 2u : 1u));
        modem_pas_metadata = MODEM_PAS_IDLE;
        mpss_stopping = false;
    }
    reject_init_pas = resume_init_pas = unknown_init_pas = 0;

    /* A second reply to a new INIT cannot terminate the first WAITQ transaction. */
    static const int64_t incomplete[] = { 2, 6, -6, -13 };
    for (unsigned i = 0; i < sizeof(incomplete) / sizeof(incomplete[0]); i++) {
        scm_script = (__typeof__(scm_script)){
            .command = SCM_PAS_INIT_IMAGE, .pas = 38u, .first = incomplete[i], .next = -1,
        };
        smc_count = last_init_count = 0;
        assert(!modem_pas_stage("modem", 38, 37, phys, size, &initialized));
        assert(smc_count == 1 && scm_script.calls == 1);
        assert(initialized == UINT32_MAX && modem_pas_metadata == MODEM_PAS_HELD);
        assert(!annibale_modem_return_quiesce() && smc_count == 1);
        modem_pas_metadata = MODEM_PAS_IDLE;
        mpss_stopping = false;
    }

    scm_script = (__typeof__(scm_script)){
        .command = SCM_PAS_INIT_IMAGE, .pas = 4u, .first = -12, .next = 0,
    };
    smc_count = last_init_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(initialized == 4 && scm_script.calls == 2 && smc_count == 3);
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == 0 && res1 == 0);
    assert(annibale_modem_return_quiesce());
    mpss_stopping = false;

    scm_script = (__typeof__(scm_script)){
        .command = SCM_PAS_MEM_SETUP, .pas = 4u, .first = 2, .next = 0,
    };
    smc_count = last_init_count = map_calls = 0;
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(scm_script.calls == 1 && smc_count == 2 && map_calls == 0);
    assert(initialized == UINT32_MAX && modem_pas_metadata == MODEM_PAS_HELD);
    assert(!annibale_modem_return_quiesce() && smc_count == 2);
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;

    scm_script = (__typeof__(scm_script)){
        .command = SCM_PAS_AUTH_AND_RESET, .pas = 4u, .first = 2, .next = 0,
    };
    smc_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == 2);
    assert(scm_script.calls == 1 && smc_count == 3 && !mpss_pas_fw_authed);
    assert(!annibale_modem_return_quiesce() && smc_count == 3);
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;

    scm_script = (__typeof__(scm_script)){
        .command = SCM_PAS_SHUTDOWN, .pas = 4u, .first = 2, .next = 0,
    };
    mock_setup_error = 2;
    smc_count = 0;
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(initialized == 4 && scm_script.calls == 1 && smc_count == 3);
    assert(modem_pas_metadata == MODEM_PAS_HELD);
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(!annibale_modem_return_quiesce() && smc_count == 3);
    mock_setup_error = 0;
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;

    scm_script.calls = smc_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == 0 && res1 == 0);
    mpss_pas_dtb_authed = true;
    annibale_modem_stop();
    assert(scm_script.calls == 1 && smc_count == 4);
    assert(mpss_pas_fw_authed && mpss_pas_dtb_authed && modem_pas_metadata == MODEM_PAS_HELD);
    assert(!annibale_modem_return_quiesce() && smc_count == 4);
    mpss_pas_fw_authed = mpss_pas_dtb_authed = false;
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;
    scm_script.command = 0;

    mock_setup_error = 2;
    smc_count = 0;
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(initialized == 4 && smc_count == 3 && strcmp(smc_seq[2], "SHUTDOWN:4") == 0);
    assert(modem_pas_metadata == MODEM_PAS_IDLE);
    mock_setup_error = 0;

    unsigned files = mock_files.count;
    strcpy(mock_files.names[0], "modem_dtb.mdt");
    mock_files.count = 1;
    smc_count = 0;
    assert(!modem_pas_stage("modem_dtb", 38, 0, phys, size, &initialized));
    assert(initialized == 38 && smc_count == 3 && strcmp(smc_seq[2], "SHUTDOWN:38") == 0);
    assert(modem_pas_metadata == MODEM_PAS_IDLE && !carveout_mapped);
    strcpy(mock_files.names[0], "modem.mdt");
    mock_files.count = files;

    smc_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(!annibale_modem_return_quiesce() && smc_count == 2);
    mpss_stopping = false;
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == 0 && res1 == 0);
    assert(mpss_pas_fw_authed && modem_pas_metadata == MODEM_PAS_IDLE);
    assert(annibale_modem_return_quiesce() && strcmp(smc_seq[3], "SHUTDOWN:4") == 0);
    mpss_stopping = false;

    smc_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    annibale_modem_stop();
    assert(mpss_stopping && modem_pas_metadata == MODEM_PAS_BUSY && smc_count == 2);
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == ECANCELED && res1 == 0);
    assert(!mpss_pas_fw_authed && strcmp(smc_seq[2], "SHUTDOWN:4") == 0);
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(annibale_modem_return_quiesce() && smc_count == 3);
    mpss_stopping = false;

    mock_setup_error = 2;
    mock_shutdown_error = 6;
    smc_count = 0;
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(modem_pas_metadata == MODEM_PAS_HELD && smc_count == 3);
    assert(!modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(!annibale_modem_return_quiesce() && smc_count == 3);
    mock_setup_error = mock_shutdown_error = 0;

    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;
    mock_auth_error = 7;
    smc_count = 0;
    assert(modem_pas_stage("modem", 4, 0, phys, size, &initialized));
    assert(modem_pas_auth(initialized, &mpss_pas_fw_authed, &res1) == 0 && res1 == 7);
    assert(!mpss_pas_fw_authed && modem_pas_metadata == MODEM_PAS_HELD);
    assert(!annibale_modem_return_quiesce() && smc_count == 3);
    mock_auth_error = 0;
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_stopping = false;
    modem_boot_arg = 0;
}

int main(void) {
    /* 1. Relocatable modem (min_paddr = 0, span = 0x5000), arginfo 0x82 succeeds cleanly. */
    static uint8_t mdt[512], b02[128], b03[256];
    for (size_t i = 0; i < sizeof(b02); i++) b02[i] = (uint8_t)(0x10 + i);
    for (size_t i = 0; i < sizeof(b03); i++) b03[i] = (uint8_t)(0x80 ^ i);
    struct ipa_elf32_phdr phs_reloc[4] = {
        { .type = 6, .paddr = 0, .filesz = 0, .memsz = 0, .flags = 0 },
        { .type = 1, .paddr = 0, .filesz = 32, .memsz = 32, .flags = (2u << 24) }, /* HASH skip */
        { .type = 1, .paddr = 0x0, .filesz = sizeof(b02), .memsz = 0x1000, .flags = (1u << 27) },
        { .type = 1, .paddr = 0x2000, .filesz = sizeof(b03), .memsz = 0x2100, .flags = (1u << 27) },
    };
    size_t mdt_sz = build_elf(mdt, 4, phs_reloc);
    mock_files.count = 3;
    strcpy(mock_files.names[0], "modem.mdt"); mock_files.data[0] = mdt; mock_files.sizes[0] = mdt_sz;
    strcpy(mock_files.names[1], "modem.b02"); mock_files.data[1] = b02; mock_files.sizes[1] = sizeof(b02);
    strcpy(mock_files.names[2], "modem.b03"); mock_files.data[2] = b03; mock_files.sizes[2] = sizeof(b03);

    reject_init_0x82 = false;
    memset(mock_carveout, 0xaa, sizeof(mock_carveout));
    uint32_t used_pas = 0;
    assert(annibale_load_mdt_image("modem", 4, 0, 0x9b080000ULL, 0x10000ULL, &used_pas));
    assert(used_pas == 4);
    assert(mem_setup_before_map == 1 && map_calls >= 1 && map_calls == unmap_calls);
    /* Non-GSI reloc sets up the full carveout: the modem heap sits beyond the image span. */
    assert(last_setup_size == 0x10000ULL);
    assert(cacheclean_calls >= 64); /* 64B dc civac across whole page */
    assert(smc_count == 2);
    assert(strcmp(smc_seq[0], "INIT:4:0x82") == 0);
    assert(strcmp(smc_seq[1], "SETUP:4:0x10000") == 0);
    assert(memcmp(mock_carveout + 0, b02, sizeof(b02)) == 0);
    for (size_t z = sizeof(b02); z < 0x1000; z++) assert(mock_carveout[z] == 0);
    assert(memcmp(mock_carveout + 0x2000, b03, sizeof(b03)) == 0);
    for (size_t z = 0x2000 + sizeof(b03); z < 0x4100; z++) assert(mock_carveout[z] == 0);

    /* 1b. When 0x82 fails, do NOT fall back to bogus 0x22; fail cleanly without mapping carveout. */
    reject_init_0x82 = true;
    smc_count = 0;
    map_calls = 0;
    assert(!annibale_load_mdt_image("modem", 4, 0, 0x9b080000ULL, 0x10000ULL, NULL));
    assert(smc_count == 1 && strcmp(smc_seq[0], "INIT:4:0x82") == 0);
    assert(map_calls == 0);
    reject_init_0x82 = false;
    test_pas_metadata();

    /* 1c. With lowdma enabled, three distinct < 4 GiB slots (pas=38 slot 0, pas=4 slot 1, assign slot 2) with VM_WIMG_DEFAULT. */
    for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) { ipa_tz_hdr_va[s] = 0; ipa_tz_hdr_pa[s] = 0; }
    lowdma_enabled = true; lowdma_map_calls = 0; smc_count = 0; last_init_count = 0; map_calls = 0; unmap_calls = 0;
    assert(annibale_load_mdt_image("modem", 38, 0, 0x9b080000ULL, 0x10000ULL, &used_pas) && used_pas == 38);
    assert(lowdma_map_calls == 1 && lowdma_map_fl == VM_WIMG_DEFAULT);
    assert(annibale_load_mdt_image("modem", 4, 0, 0x9b080000ULL, 0x10000ULL, &used_pas) && used_pas == 4);
    assert(lowdma_map_calls == 1 && last_init_count == 2);
    assert(last_init_hdr_pas[0] == 0xcf6fc000ULL && last_init_hdr_pas[1] == 0xcf70c000ULL && ipa_tz_hdr_pa[2] == 0xcf71c000ULL);
    assert(smc_count == 4 && strcmp(smc_seq[0], "INIT:38:0x82") == 0 && strcmp(smc_seq[2], "INIT:4:0x82") == 0);
    assert(memcmp(mock_lowdma + 0, mdt, mdt_sz) == 0 && memcmp(mock_lowdma + IPA_TZ_HDR_SLOT_SZ, mdt, mdt_sz) == 0);

    /* 1d. annibale_tz_assign_mem uses slot 2 for BOTH exclusive (DSM 1&2, dst_sz=24) and shared (memshare/rmtfs, dst_sz=48). */
    const uint64_t slot2_pa = 0xcf71c000ULL;
    const uint8_t *slot2 = mock_lowdma + 2u * IPA_TZ_HDR_SLOT_SZ;
    struct { uint64_t pa, sz; bool shared; } regions[3] = {
        { 0x84a00000ULL, 0x04900000ULL, false },
        { 0x89300000ULL, 0x00a80000ULL, false },
        { 0x82800000ULL, 0x00400000ULL, true },
    };
    for (unsigned r = 0; r < 3; r++) {
        uint64_t res1 = 0xdeadbeefULL;
        smc_count = 0; cacheclean_calls = 0; cacheclean_addr_count = 0; host_dsb_count = 0;
        mock_assign_rc = 0; mock_assign_res1 = 0;
        assert(annibale_tz_assign_mem(regions[r].pa, regions[r].sz, 15u, regions[r].shared, &res1) == 0 && res1 == 0);
        assert(smc_count == 1 && strcmp(smc_seq[0], "ASSIGN:0x1117") == 0);
        assert(last_assign_smc.fn == SCM_MP_ASSIGN && last_assign_smc.arginfo == 0x1117ULL);
        assert(last_assign_smc.a0 == slot2_pa + 0x040ULL && last_assign_smc.a1 == 16ULL);
        assert(last_assign_smc.a2 == slot2_pa + 0x000ULL && last_assign_smc.a3 == slot2_pa + 0x100ULL);
        assert(last_assign_smc.cacheclean_before_smc == 8u && last_assign_smc.dsb_before_smc == 1u);
        for (unsigned c = 0; c < 8u; c++) assert(cacheclean_addrs[c] == (uintptr_t)(slot2 + c * 64u));
        uint32_t src_v = 0; struct tz_assign_mem mem_v; struct tz_assign_perm dst_v[2]; uint64_t ext_v[7];
        memcpy(&src_v, slot2 + 0x000u, sizeof(src_v)); memcpy(&mem_v, slot2 + 0x040u, sizeof(mem_v));
        memcpy(dst_v, slot2 + 0x080u, sizeof(dst_v)); memcpy(ext_v, slot2 + 0x100u, sizeof(ext_v));
        assert(src_v == 3u && mem_v.addr == regions[r].pa && mem_v.size == regions[r].sz);
        if (regions[r].shared) {
            assert(dst_v[0].vmid == 3u && dst_v[0].perm == 6u && !dst_v[0].ctx && !dst_v[0].ctx_size && !dst_v[0].pad);
            assert(dst_v[1].vmid == 15u && dst_v[1].perm == 6u && !dst_v[1].ctx && !dst_v[1].ctx_size && !dst_v[1].pad);
            assert(ext_v[0] == 4ULL && ext_v[1] == slot2_pa + 0x080ULL && ext_v[2] == 48ULL);
        } else {
            assert(dst_v[0].vmid == 15u && dst_v[0].perm == 6u && !dst_v[0].ctx && !dst_v[0].ctx_size && !dst_v[0].pad);
            assert(!dst_v[1].vmid && !dst_v[1].perm && !dst_v[1].ctx && !dst_v[1].ctx_size && !dst_v[1].pad);
            assert(ext_v[0] == 4ULL && ext_v[1] == slot2_pa + 0x080ULL && ext_v[2] == 24ULL);
        }
        assert(!ext_v[3] && !ext_v[4] && !ext_v[5] && !ext_v[6]);
        for (unsigned z = 0x138u; z < 0x200u; z++) assert(slot2[z] == 0);
    }
    /* Slot 0 & slot 1 headers remain untouched after slot 2 assign calls. */
    assert(memcmp(mock_lowdma + 0, mdt, mdt_sz) == 0);
    assert(memcmp(mock_lowdma + IPA_TZ_HDR_SLOT_SZ, mdt, mdt_sz) == 0);
    /* Error propagation & zero-size guard. */
    {
        uint64_t res1 = 0;
        mock_assign_rc = -2; mock_assign_res1 = 0x1234ULL;
        assert(annibale_tz_assign_mem(0x84a00000ULL, 0x1000ULL, 15u, false, &res1) == -2);
        assert(res1 == 0x1234ULL);
        mock_assign_rc = 0; mock_assign_res1 = 0; res1 = 0x5555ULL;
        assert(annibale_tz_assign_mem(0x84a00000ULL, 0ULL, 15u, false, &res1) == -1 && res1 == 0);
        const uint32_t av[2] = { 0x16u, 0x25u }, ap[2] = { 7u, 7u }; struct tz_assign_perm dv[2]; uint64_t ev[7];
        assert(annibale_tz_assign_mem_perms(0xcdc00000ULL, 0x00c00000ULL, av, ap, 2u, &res1) == 0 && res1 == 0);
        memcpy(dv, slot2 + 0x080u, sizeof(dv)); memcpy(ev, slot2 + 0x100u, sizeof(ev));
        assert(dv[0].vmid == 0x16u && dv[0].perm == 7u && dv[1].vmid == 0x25u && dv[1].perm == 7u && ev[2] == 48ULL);
    }
    lowdma_enabled = false;

    /* 2. Non-relocatable ELF with out-of-range paddr must fail cleanly without touching carveout. */
    struct ipa_elf32_phdr phs_bad[2] = {
        { .type = 6, .paddr = 0, .filesz = 0, .memsz = 0, .flags = 0 },
        { .type = 1, .paddr = 0x10000000u, .filesz = 0, .memsz = 0x1000, .flags = 0 },
    };
    mock_files.sizes[0] = build_elf(mdt, 2, phs_bad);
    map_calls = 0;
    assert(!annibale_load_mdt_image("modem", 4, 0, 0x9b080000ULL, 0x10000ULL, NULL));
    assert(map_calls == 0);

    /* 3. modem=0 does NOT launch modem_worker_thread. */
    annibale_modem_init();
    assert(modem_inited && !worker_started && !bb_started && modem_no_wds_arg == 1);
    assert(wds_data_wanted && wds_refresh == WDS_REFRESH_NONE);
    modem_inited = false;
    boot_manual = 1;
    annibale_modem_init();
    assert(modem_wds_manual_arg == 1 && wds_data_wanted && wds_refresh == WDS_REFRESH_NONE);
    modem_inited = false;
    boot_no_wds = 0;
    annibale_modem_init();
    assert(modem_wds_manual_arg == 1 && !wds_data_wanted && wds_refresh == WDS_REFRESH_UIM);

    modem_inited = false;
    boot_bb = boot_no_wds = 1;
    boot_manual = 0;
    annibale_modem_init();
    assert(bb_started && !worker_started && modem_no_wds_arg == 1);

    /* 4. SMEM 421 crash reason sanitizes any >=5-digit identifier runs while preserving short error codes. */
    char sanitized[128];
    const char *raw = "err_fatal file.c:412 imei=123456789012345 sub=987654 line=42";
    modem_sanitize_crash_str(raw, (uint32_t)strlen(raw), sanitized, sizeof(sanitized));
    assert(strcmp(sanitized, "err_fatal file.c:412 imei=*** sub=*** line=42") == 0);

    /* 5. SMEM GLINK handshake, desc offsets, intents, reassembly & lock ordering. */
    test_glink_mpss();

    /* 6. APPS-side QMI servers (RMTFS 0x0e, MEMSHARE 0x34, SERVREG_LOCATOR 0x40) & QMI_LOC. */
    test_modem_qmi_services();
    modem_mpss_discovery_report(400, 0);
    modem_mpss_discovery_report(800, 0);

    printf("ok  test-annibale-modem-loader (relocatable ELF, PAS order, HYP_ASSIGN, modem=0 gate, SMEM 421, GLINK IPCRTR, RMTFS/MEMSHARE/SERVREG/LOC)\n");
    return 0;
}
