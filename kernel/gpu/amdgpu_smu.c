/* amdgpu_smu.c -- SMU 11.0.7: clocks, temperatures, boost.
 */
#include "amdgpu_int.h"

#define STAGE_SMU_METRICS_OFF 0x01618000ull /* 4 KB SMU 11.0.7 SmuMetrics_t     */
#define STAGE_SMU_PPT_OFF     0x01619000ull /* 4 KB SMU 11.0.7 PPTable_t (1668B)*/
#define STAGE_SMU_TOOLS_OFF   0x0161A000ull /* 4 KB SMU PMSTATUSLOG tools buf   */
#define STAGE_SMU_LOG_OFF     0x0161B000ull /* 16 KB SMU DramLog buffer         */

/* ------------------------------------------- SMU 11.0.7 Clock Telemetry & Safe Boost */
#define SMU_MSG_GET_VERSION            0x02u
#define SMU_MSG_SET_ALLOWED_LO         0x04u
#define SMU_MSG_SET_ALLOWED_HI         0x05u
#define SMU_MSG_ENABLE_ALL_FEATURES    0x06u
#define SMU_MSG_ENABLE_FEATURES_LO     0x08u
#define SMU_MSG_ENABLE_FEATURES_HI     0x09u
#define SMU_MSG_GET_RUNNING_LO         0x0Cu
#define SMU_MSG_GET_RUNNING_HI         0x0Du
#define SMU_MSG_SET_DRIVER_DRAM_HI     0x0Eu
#define SMU_MSG_SET_DRIVER_DRAM_LO     0x0Fu
#define SMU_MSG_SET_TOOLS_DRAM_HI      0x10u
#define SMU_MSG_SET_TOOLS_DRAM_LO      0x11u
#define SMU_MSG_TRANSFER_SMU2DRAM      0x12u
#define SMU_MSG_TRANSFER_DRAM2SMU      0x13u
#define SMU_MSG_USE_DEFAULT_PPTABLE    0x14u
#define SMU_MSG_GET_DPM_FREQ_BY_IDX    0x1Fu
#define SMU_MSG_DRAM_LOG_ADDR_HI       0x21u
#define SMU_MSG_SET_WORKLOAD_MASK      0x22u
/* SetWorkloadMask argument bits (WORKLOAD_PPLIB_*_BIT, Linux
   smu11_driver_if_sienna_cichlid.h): DEFAULT 0, FULL_SCREEN_3D 1, POWER_SAVING 2,
   VIDEO 3, VR 4, COMPUTE 5, CUSTOM 6. */
#define SMU_WORKLOAD_PPLIB_COMPUTE_BIT 5u
#define SMU_MSG_DRAM_LOG_ADDR_LO       0x27u
#define SMU_MSG_DISALLOW_GFXOFF        0x29u
#define SMU_MSG_DRAM_LOG_SET_SIZE      0x2Fu
#define SMU_MSG_SET_SYS_VIRT_HI        0x31u
#define SMU_MSG_RUN_DC_BTC             0x36u
#define SMU_MSG_SET_SYS_VIRT_LO        0x38u
#define SMU_TABLE_PPTABLE              0u
#define SMU_TABLE_SMU_METRICS          5u
#define SMU_PPCLK_SOCCLK               1u
#define SMU_PPCLK_UCLK                 2u
#define SMU_PPCLK_FCLK                 3u
#define SMU_SIENNA_PPTABLE_SIZE        1668u /* sizeof(PPTable_t) verified Linux 6.12 */
#define SMU_SIENNA_DRV_HDR_SIZE        802u  /* offsetof(smu_11_0_7_powerplay_table, smc_pptable) */
#define SMU_SIENNA_I2C_OFF             1344u /* offsetof(PPTable_t, I2cControllers) */
#define SMU_SIENNA_I2C_LEN             292u  /* I2cControllers..BoardReserved (1344..1636) */
#define SMU_SIENNA_FREQ_GFX_OFF        524   /* offsetof(PPTable_t, FreqTableGfx) */
#define SMU_SIENNA_FREQ_UCLK_OFF       604   /* offsetof(PPTable_t, FreqTableUclk) */
#define SMU_SIENNA_FREQ_FCLK_OFF       692   /* offsetof(PPTable_t, FreqTableFclk) */
#define PPSMC_Result_OK                1u

/* SmuMetrics_t u16 element indices (smu11_driver_if_sienna_cichlid.h) */
#define SMU_METRICS_AVG_GFXCLK_POSTDS_IDX 27
#define SMU_METRICS_AVG_FCLK_POSTDS_IDX   29
#define SMU_METRICS_AVG_UCLK_POSTDS_IDX   31
#define SMU_METRICS_AVG_GFX_ACTIVITY_IDX  32
#define SMU_METRICS_AVG_UMC_ACTIVITY_IDX  33
#define SMU_METRICS_AVG_SOCKET_PWR_IDX    36
#define SMU_METRICS_TEMP_EDGE_IDX         37
#define SMU_METRICS_TEMP_HOTSPOT_IDX      38
#define SMU_METRICS_TEMP_MEM_IDX          39

/* ACPI VFCT & AtomBIOS table offsets (atomfirmware.h / amdgpu_bios.c) */
#define UEFI_ACPI_VFCT_SIZE              76u   /* sizeof(UEFI_ACPI_VFCT) = 0x4C */
#define UEFI_ACPI_VFCT_IMG_OFF           0x34u /* offsetof(UEFI_ACPI_VFCT, VBIOSImageOffset) */
#define VFCT_IMAGE_HEADER_SIZE           28u   /* sizeof(VFCT_IMAGE_HEADER) */
#define ATOM_COMMON_HDR_SIZE             4
#define ATOM_COMMON_HDR_FMT_REV_OFF      2  /* atom_common_table_header.format_revision */
#define ATOM_COMMON_HDR_CNT_REV_OFF      3  /* atom_common_table_header.content_revision */
#define ATOM_DATA_TBL_SMC_DPM_INFO       2  /* atom_master_list_of_data_tables_v2_1.smc_dpm_info */
#define ATOM_DATA_TBL_POWERPLAYINFO      15 /* atom_master_list_of_data_tables_v2_1.powerplayinfo */
#define SMU11_PPTABLE_REV_OFF            4  /* smu_11_0_7_powerplay_table.table_revision */
#define SMU_11_0_7_TABLE_FORMAT_REVISION 15u

/* SMU 11.0.7 feature bit indices (smu11_driver_if_sienna_cichlid.h) */
#define FEATURE_DPM_PREFETCHER_BIT 0u
#define FEATURE_DPM_GFXCLK_BIT     1u
#define FEATURE_DPM_FCLK_BIT       4u
#define FEATURE_DPM_SOCCLK_BIT     5u
#define FEATURE_DPM_MP0CLK_BIT     6u
#define FEATURE_PPT_BIT            24u
#define FEATURE_TDC_BIT            25u
#define FEATURE_VR0HOT_BIT         29u
#define FEATURE_FW_CTF_BIT         31u
#define FEATURE_FAN_CONTROL_BIT    32u
#define FEATURE_THERMAL_BIT        33u
#define FEATURE_GFX_SS_BIT         37u
#define FEATURE_APCC_DFLL_BIT      42u

#define GUARD_PIN_MAX 2000u

/* SMU 13.0.4 VBIOS/display mailbox (dcn314_smu.c / smu13_driver_if_v13_0_4.h). */
#define VBIOSSMC_MSG_SET_DISPCLK_FREQ         0x04u
#define VBIOSSMC_MSG_SET_DPPCLK_FREQ          0x06u
#define VBIOSSMC_MSG_SET_VBIOS_DRAM_ADDR_HIGH 0x0Eu
#define VBIOSSMC_MSG_SET_VBIOS_DRAM_ADDR_LOW  0x0Fu
#define VBIOSSMC_MSG_TRANSFER_TABLE_SMU2DRAM  0x10u
#define SMU13_TABLE_DPMCLOCKS                 4u
#define SMU13_DCFCLK_DPM_LEVELS               8u
#define SMU13_DISPCLK_DPM_LEVELS              8u
#define SMU13_DPPCLK_DPM_LEVELS               8u
#define SMU13_SOCCLK_DPM_LEVELS               8u
#define SMU13_VCN_DPM_LEVELS                  8u
#define SMU13_SOC_VOLTAGE_LEVELS              8u
#define SMU13_DF_PSTATE_LEVELS                4u
#define SMU13_DPM_CLOCK_VALID_MIN_MHZ         2u
#define SMU13_DPM_CLOCK_VALID_MAX_MHZ         99999u
#define SMU13_DISPCLK_HEADROOM_MHZ            16u
#define SMU13_DISPCLK_MIN_MHZ                 100u
#define SMU_MAILBOX_READY_TIMEOUT_US          500000ull
#define SMU_MAILBOX_RESPONSE_TIMEOUT_US       1000000ull
#define SMU_MAILBOX_POLL_STEP_US              50u
#define SMU13_VBIOS_RESPONSE_FAILED           0xFFu
#define DENTIST_DID_MIN                       8u
#define DENTIST_DID_QUARTER_MAX               63u
#define DENTIST_DID_HALF_MAX                  95u
#define DENTIST_DID_HALF_BASE                 32u
#define DENTIST_FALLBACK_VCO_MHZ 2400u /* conservative floor when CLK1 VCO is not queried */

typedef struct Smu13DfPstate {
    u32 fclk;
    u32 memclk;
    u32 voltage;
    u8 wck_ratio;
    u8 spare[3];
} Smu13DfPstate;

typedef struct Smu13DpmClocks {
    u32 dcf_clocks[SMU13_DCFCLK_DPM_LEVELS];
    u32 disp_clocks[SMU13_DISPCLK_DPM_LEVELS];
    u32 dpp_clocks[SMU13_DPPCLK_DPM_LEVELS];
    u32 soc_clocks[SMU13_SOCCLK_DPM_LEVELS];
    u32 v_clocks[SMU13_VCN_DPM_LEVELS];
    u32 d_clocks[SMU13_VCN_DPM_LEVELS];
    u32 soc_voltage[SMU13_SOC_VOLTAGE_LEVELS];
    Smu13DfPstate df_pstate_table[SMU13_DF_PSTATE_LEVELS];
    u8 num_dcf_levels;
    u8 num_disp_levels;
    u8 num_soc_levels;
    u8 num_vcn_levels;
    u8 num_df_pstates;
    u8 spare[3];
    u32 min_gfx_clk;
    u32 max_gfx_clk;
} Smu13DpmClocks;

/* ACPI VFCT / AtomBIOS VBIOS ROM header constants */
#define VBIOS_MIN_ROM_BYTES         0x200u
#define VBIOS_ROM_SIGNATURE_0       0x55u
#define VBIOS_ROM_SIGNATURE_1       0xAAu
#define VBIOS_ATOM_MIN_OFFSET       0x40u
#define VBIOS_ATOM_HEADER_BYTES     36u
#define VBIOS_ATOM_SIGNATURE_OFFSET 4u
#define VBIOS_ATOM_SIGNATURE_LEN    4u
#define VBIOS_MASTER_DATA_MIN_BYTES 64u
#define VBIOS_POWERPLAY_MIN_BYTES   24u
#define VBIOS_SIENNA_FORMAT_ID      0x80u
#define VBIOS_SMC_DPM_MIN_BYTES     8u
#define VBIOS_SMC_DPM_HEADER_BYTES  4u

static u32 s_smu13_dispclk_mhz;
static u32 s_smu13_dppclk_mhz;
static int s_smu13_dpm_limits_valid;
static u32 s_smu13_min_dispclk_mhz;
static u32 s_smu13_max_dispclk_mhz;
static u32 s_smu13_min_dppclk_mhz;
static u32 s_smu13_max_dppclk_mhz;

static u32 smu_wait_response(u8 base_index, u32 response_reg, u64 timeout_us)
{
    u32 response = 0u;
    u64 start_us = time_us();

    for (;;) {
        response = ip_r32(HWID_MP1, base_index, response_reg);

        if (response != 0u) {
            break;
        }

        if (time_us() - start_us >= timeout_us) {
            break;
        }

        amdgpu_poll_pause(start_us, SMU_MAILBOX_POLL_STEP_US, &s_fw_imgs[0]);
    }

    return response;
}

static u32 smu_send_mailbox(u32 msg_reg, u32 param_reg, u32 response_reg, u32 msg, u32 param,
                            u32 *out_arg)
{
    u8 base_index = s_regs.mp1_base_idx;
    u32 response = smu_wait_response(base_index, response_reg, SMU_MAILBOX_READY_TIMEOUT_US);

    if (response == 0u) {
        return 0u;
    }

    ip_w32(HWID_MP1, base_index, response_reg, 0u);
    ip_w32(HWID_MP1, base_index, param_reg, param);
    ip_w32(HWID_MP1, base_index, msg_reg, msg);

    response = smu_wait_response(base_index, response_reg, SMU_MAILBOX_RESPONSE_TIMEOUT_US);

    if (out_arg) {
        *out_arg = ip_r32(HWID_MP1, base_index, param_reg);
    }

    return response;
}

int smu_send_msg(u32 msg, u32 param, u32 *out_arg)
{
    return smu_send_mailbox(MP1_C2PMSG_66, MP1_C2PMSG_82, MP1_C2PMSG_90, msg, param, out_arg) ==
           PPSMC_Result_OK;
}

/* SMU 13.0.4 (Phoenix / Hawk Point): power up GFX via IMU after PSP RLC autoload
 * (matching Linux smu_v13_0_set_gfx_power_up_by_imu). */
int smu13_enable_gfx_imu(void)
{
    if (!s_hw_info.is_phoenix) {
        return 0;
    }

    u32 arg = 0;

    int ok = smu_send_msg(SMU13_MSG_ENABLE_GFX_IMU, SMU13_ENABLE_IMU_GFXOFF_EN, &arg);
    if (!ok) {
        kprintf("    SMU13 EnableGfxImu FAILED (RESP90=0x%08x ARG82=0x%08x)\n",
                ip_r32(HWID_MP1, s_regs.mp1_base_idx, MP1_C2PMSG_90), arg);
        return 0;
    }

    return 1;
}

static int smu13_vbios_send_msg(u32 msg, u32 param, u32 *out_arg)
{
    u32 mailbox_arg = 0u;
    u32 response =
        smu_send_mailbox(MP1_C2PMSG_67, MP1_C2PMSG_83, MP1_C2PMSG_91, msg, param, &mailbox_arg);

    if (response == SMU13_VBIOS_RESPONSE_FAILED) {
        ip_w32(HWID_MP1, s_regs.mp1_base_idx, MP1_C2PMSG_91, PPSMC_Result_OK);
        return 0;
    }

    if (response != PPSMC_Result_OK) {
        return 0;
    }

    if (out_arg) {
        *out_arg = mailbox_arg;
    }

    return 1;
}

static void smu13_scan_clock_bounds(const u32 *clocks, u32 count, u32 *min_out, u32 *max_out)
{
    u32 min_mhz = 0u;
    u32 max_mhz = 0u;

    for (u32 i = 0u; i < count; i++) {
        u32 value = clocks[i];

        if (value < SMU13_DPM_CLOCK_VALID_MIN_MHZ || value > SMU13_DPM_CLOCK_VALID_MAX_MHZ) {
            continue;
        }

        if (min_mhz == 0u || value < min_mhz) {
            min_mhz = value;
        }

        if (value > max_mhz) {
            max_mhz = value;
        }
    }

    *min_out = min_mhz;
    *max_out = max_mhz;
}

/* Read Phoenix DISPCLK/DPPCLK DPM limits from SMU 13.0.4 (dcn314_clk_mgr.c).
 * Refuses to invent limits if the firmware table cannot be transferred. */
static int smu13_query_disp_clock_limits(void)
{
    if (s_smu13_dpm_limits_valid) {
        return 1;
    }

    if (!s_stage_cpu) {
        kprintf("amdgpu: SMU13 DPM clock query unavailable (no staging aperture)\n");
        return 0;
    }

    stage_zero_vram(STAGE_SMU_METRICS_OFF, sizeof(Smu13DpmClocks));
    amdgpu_hdp_flush();

    u64 table_mc = stage_mc_addr(STAGE_SMU_METRICS_OFF);

    if (!smu13_vbios_send_msg(VBIOSSMC_MSG_SET_VBIOS_DRAM_ADDR_HIGH, (u32)(table_mc >> 32), NULL) ||
        !smu13_vbios_send_msg(VBIOSSMC_MSG_SET_VBIOS_DRAM_ADDR_LOW, (u32)table_mc, NULL) ||
        !smu13_vbios_send_msg(VBIOSSMC_MSG_TRANSFER_TABLE_SMU2DRAM, SMU13_TABLE_DPMCLOCKS, NULL)) {
        kprintf("amdgpu: SMU13 DPM clock table transfer failed\n");
        return 0;
    }

    amdgpu_hdp_invalidate();

    Smu13DpmClocks table;
    volatile u32 *src = (volatile u32 *)(s_stage_cpu + STAGE_SMU_METRICS_OFF);
    u32 *dst = (u32 *)&table;

    for (usize i = 0u; i < sizeof(table) / sizeof(u32); i++) {
        dst[i] = src[i];
    }

    if (table.num_disp_levels == 0u || table.num_disp_levels > SMU13_DISPCLK_DPM_LEVELS) {
        kprintf("amdgpu: SMU13 DPM clock table invalid (num_disp_levels=%u)\n",
                table.num_disp_levels);
        return 0;
    }

    u32 min_disp = 0u;
    u32 max_disp = 0u;
    u32 min_dpp = 0u;
    u32 max_dpp = 0u;
    smu13_scan_clock_bounds(table.disp_clocks, table.num_disp_levels, &min_disp, &max_disp);
    smu13_scan_clock_bounds(table.dpp_clocks, table.num_disp_levels, &min_dpp, &max_dpp);

    if (max_disp == 0u || max_dpp == 0u) {
        kprintf("amdgpu: SMU13 DPM clock table reported zero display limits\n");
        return 0;
    }

    s_smu13_min_dispclk_mhz = min_disp ? min_disp : SMU13_DISPCLK_MIN_MHZ;
    s_smu13_max_dispclk_mhz = max_disp;
    s_smu13_min_dppclk_mhz = min_dpp ? min_dpp : SMU13_DISPCLK_MIN_MHZ;
    s_smu13_max_dppclk_mhz = max_dpp;
    s_smu13_dpm_limits_valid = 1;

    kprintf("amdgpu: SMU13 DPM display limits: DISPCLK %u..%u MHz, DPPCLK %u..%u MHz (%u levels)\n",
            s_smu13_min_dispclk_mhz, s_smu13_max_dispclk_mhz, s_smu13_min_dppclk_mhz,
            s_smu13_max_dppclk_mhz, table.num_disp_levels);
    return 1;
}

static u32 dcn314_dentist_estimate_dispclk_mhz(void)
{
    u32 dentist = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
    u32 divider_id = (dentist >> DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_RDIVIDER__SHIFT) &
                     DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_RDIVIDER_MASK;

    if (divider_id < DENTIST_DID_MIN) {
        return 0u;
    }

    /* AMD DFS DID encoding (clk_mgr.c): divider = divider_id / 4 for 8..63, (divider_id - 32) / 2
     * for 64..95. */
    if (divider_id <= DENTIST_DID_QUARTER_MAX) {
        return (DENTIST_FALLBACK_VCO_MHZ * 4u) / divider_id;
    }

    if (divider_id <= DENTIST_DID_HALF_MAX) {
        return (DENTIST_FALLBACK_VCO_MHZ * 2u) / (divider_id - DENTIST_DID_HALF_BASE);
    }

    return DENTIST_FALLBACK_VCO_MHZ / (divider_id - DENTIST_BASE_DID_2);
}

static int smu13_set_clock_freq(const char *clock_name, u32 msg, u32 target_mhz, u32 current_mhz,
                                int allow_lower, u32 *tracked_mhz)
{
    if (!allow_lower && current_mhz >= target_mhz) {
        return 1;
    }

    if (allow_lower && current_mhz <= target_mhz) {
        return 1;
    }

    u32 actual_mhz = 0u;

    if (!smu13_vbios_send_msg(msg, target_mhz, &actual_mhz)) {
        kprintf("amdgpu: SMU13 %s(%u MHz) failed (cur=%u MHz)\n", clock_name, target_mhz,
                current_mhz);
        return 0;
    }

    *tracked_mhz = actual_mhz ? actual_mhz : target_mhz;
    kprintf("amdgpu: SMU13 %s %s to %u MHz (req=%u MHz)\n", clock_name,
            allow_lower ? "lowered" : "raised", *tracked_mhz, target_mhz);
    return 1;
}

/* Ensure Phoenix DISPCLK and DPPCLK are high enough for pclk_khz (dcn314_smu.c). */
int smu13_ensure_disp_clocks(u32 pclk_khz)
{
    if (!s_hw_info.is_phoenix || pclk_khz == 0u) {
        return 1;
    }

    if (!smu13_query_disp_clock_limits()) {
        return 0;
    }

    u32 required_mhz = (pclk_khz + 999u) / 1000u + SMU13_DISPCLK_HEADROOM_MHZ;

    if (required_mhz < s_smu13_min_dispclk_mhz) {
        required_mhz = s_smu13_min_dispclk_mhz;
    }

    if (required_mhz > s_smu13_max_dispclk_mhz || required_mhz > s_smu13_max_dppclk_mhz) {
        kprintf("amdgpu: SMU13 requested %u MHz exceeds DPM limits (DISPCLK max=%u, DPPCLK "
                "max=%u)\n",
                required_mhz, s_smu13_max_dispclk_mhz, s_smu13_max_dppclk_mhz);
        return 0;
    }

    u32 current_dispclk_mhz =
        s_smu13_dispclk_mhz ? s_smu13_dispclk_mhz : dcn314_dentist_estimate_dispclk_mhz();
    u32 current_dppclk_mhz = s_smu13_dppclk_mhz ? s_smu13_dppclk_mhz : current_dispclk_mhz;

    if (current_dispclk_mhz >= required_mhz && current_dppclk_mhz >= required_mhz) {
        return 1;
    }

    u32 prev_dispclk_mhz = current_dispclk_mhz;
    int dispclk_raised = (current_dispclk_mhz < required_mhz);

    if (!smu13_set_clock_freq("DISPCLK", VBIOSSMC_MSG_SET_DISPCLK_FREQ, required_mhz,
                              current_dispclk_mhz, 0, &s_smu13_dispclk_mhz)) {
        return 0;
    }

    if (!smu13_set_clock_freq("DPPCLK", VBIOSSMC_MSG_SET_DPPCLK_FREQ, required_mhz,
                              current_dppclk_mhz, 0, &s_smu13_dppclk_mhz)) {
        if (dispclk_raised && prev_dispclk_mhz >= s_smu13_min_dispclk_mhz) {
            (void)smu13_set_clock_freq("DISPCLK", VBIOSSMC_MSG_SET_DISPCLK_FREQ, prev_dispclk_mhz,
                                       s_smu13_dispclk_mhz, 1, &s_smu13_dispclk_mhz);
        }

        return 0;
    }

    return 1;
}

/* Lower Phoenix DISPCLK and DPPCLK back down after reverting to a lower-clock mode. */
int smu13_lower_disp_clocks(u32 pclk_khz)
{
    if (!s_hw_info.is_phoenix || pclk_khz == 0u || !s_smu13_dpm_limits_valid) {
        return 1;
    }

    u32 current_dispclk_mhz =
        s_smu13_dispclk_mhz ? s_smu13_dispclk_mhz : dcn314_dentist_estimate_dispclk_mhz();
    u32 current_dppclk_mhz = s_smu13_dppclk_mhz ? s_smu13_dppclk_mhz : current_dispclk_mhz;
    u32 required_mhz = (pclk_khz + 999u) / 1000u + SMU13_DISPCLK_HEADROOM_MHZ;
    u32 disp_target_mhz =
        (required_mhz > s_smu13_min_dispclk_mhz) ? required_mhz : s_smu13_min_dispclk_mhz;
    u32 dpp_target_mhz =
        (required_mhz > s_smu13_min_dppclk_mhz) ? required_mhz : s_smu13_min_dppclk_mhz;

    if (disp_target_mhz > s_smu13_max_dispclk_mhz || dpp_target_mhz > s_smu13_max_dppclk_mhz) {
        return 0;
    }

    int ok = 1;

    if (current_dispclk_mhz > disp_target_mhz) {
        ok &= smu13_set_clock_freq("DISPCLK", VBIOSSMC_MSG_SET_DISPCLK_FREQ, disp_target_mhz,
                                   current_dispclk_mhz, 1, &s_smu13_dispclk_mhz);
    }

    if (current_dppclk_mhz > dpp_target_mhz) {
        ok &= smu13_set_clock_freq("DPPCLK", VBIOSSMC_MSG_SET_DPPCLK_FREQ, dpp_target_mhz,
                                   current_dppclk_mhz, 1, &s_smu13_dppclk_mhz);
    }

    return ok;
}

/* Keep Phoenix GFX awake so direct MMIO accesses to GC/GFXHUB/SDMA never hit GFXOFF. */
int smu13_disallow_gfxoff(void)
{
    if (!s_hw_info.is_phoenix) {
        return 0;
    }

    u32 arg = 0;

    int ok = smu_send_msg(SMU13_MSG_DISALLOW_GFXOFF, 0u, &arg);
    if (!ok) {
        kprintf("    SMU13 DisallowGfxOff failed (RESP90=0x%08x ARG82=0x%08x)\n",
                ip_r32(HWID_MP1, s_regs.mp1_base_idx, MP1_C2PMSG_90), arg);
        return 0;
    }

    return 1;
}

int smu_get_dpm_minmax(u32 clk_id, u32 *min_mhz, u32 *max_mhz, u32 *nlevels)
{
    if (!s_hw_info.is_navi21) {
        return 0;
    }

    u32 cnt = 0, lo = 0, hi = 0;
    if (!smu_send_msg(SMU_MSG_GET_DPM_FREQ_BY_IDX, (clk_id << 16) | 0xFFu, &cnt)) {
        return 0;
    }

    cnt &= 0x7FFFFFFFu;

    if (!cnt) {
        return 0;
    }

    smu_send_msg(SMU_MSG_GET_DPM_FREQ_BY_IDX, (clk_id << 16) | 0u, &lo);
    smu_send_msg(SMU_MSG_GET_DPM_FREQ_BY_IDX, (clk_id << 16) | (cnt - 1u), &hi);

    if (min_mhz) {
        *min_mhz = lo & 0x7FFFFFFFu;
    }

    if (max_mhz) {
        *max_mhz = hi & 0x7FFFFFFFu;
    }

    if (nlevels) {
        *nlevels = cnt;
    }

    return 1;
}

void amdgpu_cmd_clocks_ex(int dump_raw)
{
    if (!amdgpu_stage_init()) {
        kprintf("  clocks: no live AMD GPU available\n");
        return;
    }

    if (!s_hw_info.is_navi21) {
        kprintf("  clocks: SMU 11.0.7 telemetry is Navi 21 only (Phoenix APU clocks are managed by "
                "BIOS/MP1 13.0.4)\n");
        return;
    }

    if (!s_psp_booted && ip_r32(HWID_MP1, 0, MP1_C2PMSG_90) == 0) {
        kprintf("amdgpu: SMU not booted\n");
        return;
    }

    u32 ver = 0, fl = 0, fh = 0;
    int ok_v = smu_send_msg(SMU_MSG_GET_VERSION, 0u, &ver);
    smu_send_msg(SMU_MSG_GET_RUNNING_LO, 0u, &fl);
    smu_send_msg(SMU_MSG_GET_RUNNING_HI, 0u, &fh);
    kprintf("  SMU 11.0.7: ver=0x%08x (ok=%d)  features=0x%08x_%08x\n", ver, ok_v, fh, fl);

    /* Transfer live SmuMetrics table to BAR0-visible VRAM staging page. */
    stage_zero_vram(STAGE_SMU_METRICS_OFF, 4096);
    amdgpu_hdp_flush();

    u64 m_mc = stage_mc_addr(STAGE_SMU_METRICS_OFF);
    if (smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_HI, (u32)(m_mc >> 32), NULL) &&
        smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_LO, (u32)m_mc, NULL) &&
        smu_send_msg(SMU_MSG_TRANSFER_SMU2DRAM, SMU_TABLE_SMU_METRICS, NULL)) {
        amdgpu_hdp_invalidate();
        volatile u32 *m32 = (volatile u32 *)(s_stage_cpu + STAGE_SMU_METRICS_OFF);
        volatile u16 *m16 = (volatile u16 *)(s_stage_cpu + STAGE_SMU_METRICS_OFF);
        int is_v3 = (ver >= 0x003A4900u); /* SmuMetrics_V3_t (Linux 6.12 sienna_cichlid_ppt.c) */
        /* PPCLK_COUNT = 13 -> CurrClock[13] = 52 B (u16[0..25]); AvgGFX_PostDs=u16[27],
           AvgFCLK_PostDs=u16[29], AvgUCLK_PostDs=u16[31], Power=u16[36], Edge=u16[37],
           Hotspot=u16[38], Mem=u16[39]; FanSpeed=u16[83] in V3 (after ThrottlingPercentage[64]),
           u16[51] in V1. */
        u16 pwr = m16[SMU_METRICS_AVG_SOCKET_PWR_IDX];
        u16 t_edge = m16[SMU_METRICS_TEMP_EDGE_IDX];
        u16 t_hot = m16[SMU_METRICS_TEMP_HOTSPOT_IDX];
        u16 t_mem = m16[SMU_METRICS_TEMP_MEM_IDX];
        u16 fan = is_v3 ? m16[83] : m16[51];
        kprintf("  Live Clocks: GFX=%u MHz  UCLK(GDDR6)=%u MHz  FCLK=%u MHz  SOC=%u MHz\n",
                m32[SMU_PPCLK_GFXCLK], m32[SMU_PPCLK_UCLK], m32[SMU_PPCLK_FCLK],
                m32[SMU_PPCLK_SOCCLK]);
        kprintf("  Avg  Clocks: GFX=%u MHz  UCLK=%u MHz  FCLK=%u MHz  Act(GFX/UCLK)=%u%%/%u%%\n",
                m16[SMU_METRICS_AVG_GFXCLK_POSTDS_IDX], m16[SMU_METRICS_AVG_UCLK_POSTDS_IDX],
                m16[SMU_METRICS_AVG_FCLK_POSTDS_IDX], m16[SMU_METRICS_AVG_GFX_ACTIVITY_IDX],
                m16[SMU_METRICS_AVG_UMC_ACTIVITY_IDX]);
        kprintf("  Sensors(%s): Power=%u W  Edge=%u C  Hotspot=%u C  Mem=%u C  Fan=%u RPM\n",
                is_v3 ? "V3" : "V1", pwr, t_edge, t_hot, t_mem, fan);

        if (dump_raw || (pwr == 0 && t_edge == 0 && (fl | fh) != 0)) {
            kprintf("  Metrics[12..23]: %08x %08x %08x %08x %08x %08x\n", m32[12], m32[13], m32[14],
                    m32[15], m32[16], m32[17]);
            kprintf("                   %08x %08x %08x %08x %08x %08x\n", m32[18], m32[19], m32[20],
                    m32[21], m32[22], m32[23]);

            if (dump_raw) {
                kprintf("  Metrics[24..43]: %08x %08x %08x %08x %08x %08x\n", m32[24], m32[25],
                        m32[26], m32[27], m32[28], m32[29]);
                kprintf("                   %08x %08x %08x %08x %08x %08x\n", m32[30], m32[31],
                        m32[32], m32[33], m32[34], m32[35]);
                kprintf("                   %08x %08x %08x %08x %08x %08x %08x %08x\n", m32[36],
                        m32[37], m32[38], m32[39], m32[40], m32[41], m32[42], m32[43]);
            }
        }
    } else {
        kprintf("  Live Clocks: SmuMetrics transfer rejected (DPM may not be enabled yet)\n");
    }

    static const char *const cname[4] = {"GFXCLK", "SOCCLK", "UCLK", "FCLK"};
    for (u32 c = 0; c < 4u; c++) {
        u32 lo = 0, hi = 0, n = 0;
        if (smu_get_dpm_minmax(c, &lo, &hi, &n)) {
            kprintf("  DPM %-6s:  %u..%u MHz (%u levels)\n", cname[c], lo, hi, n);
        }
    }
}

static void amdgpu_cmd_clocks(void) { amdgpu_cmd_clocks_ex(0); }

/* Locate the raw AMD VBIOS ROM image inside ACPI VFCT (read-only). */
int amdgpu_vbios_find_image(const u8 **image_out, u32 *size_out, int verbose)
{
    const u8 *vfct = acpi_find("VFCT");
    if (!vfct) {
        if (verbose) {
            kprintf("  vbios: ACPI VFCT table not present\n");
        }

        return 0;
    }

    u32 vlen = *(const u32 *)(vfct + 4);
    if (vlen < UEFI_ACPI_VFCT_SIZE) {
        if (verbose) {
            kprintf("  vbios: ACPI VFCT too short (%u B)\n", vlen);
        }

        return 0;
    }

    /* UEFI_ACPI_VFCT: 36B ACPI hdr + 16B UUID + u32 VBIOSImageOffset @ +0x34 (52) */
    u32 img_off = *(const u32 *)(vfct + UEFI_ACPI_VFCT_IMG_OFF);
    if (img_off < UEFI_ACPI_VFCT_IMG_OFF || img_off >= vlen) {
        img_off = UEFI_ACPI_VFCT_SIZE;
    }

    if (verbose) {
        kprintf("  vbios: ACPI VFCT found (len=%u B, VBIOSImageOffset=0x%x)\n", vlen, img_off);
    }

    const u8 *rom = NULL;
    u32 ilen = 0;

    /* Pass 1: standard VFCT_IMAGE_HEADER (28 bytes: ImageLength @ +24, VbiosContent @ +28). */
    u32 off = img_off;
    while (off + VFCT_IMAGE_HEADER_SIZE <= vlen) {
        u32 pbus = *(const u32 *)(vfct + off + 0);
        u32 pdev = *(const u32 *)(vfct + off + 4);
        u32 pfn = *(const u32 *)(vfct + off + 8);
        u16 ven = *(const u16 *)(vfct + off + 12);
        u16 dev = *(const u16 *)(vfct + off + 14);

        u32 len = *(const u32 *)(vfct + off + 24);
        if (!len || off + VFCT_IMAGE_HEADER_SIZE + len > vlen) {
            break;
        }

        const u8 *img = vfct + off + VFCT_IMAGE_HEADER_SIZE;

        if (verbose) {
            kprintf("    VFCT image: %02x:%02x.%u %04x:%04x  len=%u B  sig=%02x %02x\n", pbus, pdev,
                    pfn, ven, dev, len, img[0], img[1]);
        }

        if (len >= 0x200u && img[0] == 0x55u && img[1] == 0xAAu &&
            (ven == PCI_VENDOR_AMD || !rom)) {
            rom = img;
            ilen = len;

            if (ven == PCI_VENDOR_AMD) {
                break;
            }
        }

        off += VFCT_IMAGE_HEADER_SIZE + len;
    }

    /* Pass 2: fallback scan for PCI ROM signature + AtomBIOS "ATOM" header anywhere in VFCT. */
    if (!rom) {
#pragma pack(push, 1)
        typedef struct VbiosRomPrefix {
            u8 signature[2];
            u8 reserved[0x46];
            u16 atom_header_offset;
        } VbiosRomPrefix;
#pragma pack(pop)

        for (u32 pos = UEFI_ACPI_VFCT_IMG_OFF; pos + VBIOS_MIN_ROM_BYTES <= vlen; pos++) {
            VbiosRomPrefix prefix;
            memcpy(&prefix, vfct + pos, sizeof prefix);

            if (prefix.signature[0] == VBIOS_ROM_SIGNATURE_0 &&
                prefix.signature[1] == VBIOS_ROM_SIGNATURE_1) {
                u16 atom_offset = prefix.atom_header_offset;

                if (atom_offset >= VBIOS_ATOM_MIN_OFFSET &&
                    pos + atom_offset + VBIOS_ATOM_HEADER_BYTES <= vlen &&
                    memcmp(vfct + pos + atom_offset + VBIOS_ATOM_SIGNATURE_OFFSET, "ATOM",
                           VBIOS_ATOM_SIGNATURE_LEN) == 0) {
                    rom = vfct + pos;
                    ilen = vlen - pos;

                    if (verbose) {
                        kprintf("    VFCT fallback scan matched VBIOS @ +0x%x (%u B)\n", pos, ilen);
                    }

                    break;
                }
            }
        }
    }

    if (!rom) {
        if (verbose) {
            kprintf("    (no VBIOS ROM image found in VFCT)\n");
        }

        return 0;
    }

    if (image_out) {
        *image_out = rom;
    }

    if (size_out) {
        *size_out = ilen;
    }

    return 1;
}

#pragma pack(push, 1)
typedef struct SiennaPptableSummary {
    u8 header[12];
    u16 socket_power_limit_ac;
} SiennaPptableSummary;
#pragma pack(pop)

/* Extract and assemble Sienna Cichlid PPTable_t (1668 B) + smc_dpm_info from ACPI VFCT AtomBIOS
   (Linux 6.12 UEFI_ACPI_VFCT + atomfirmware.h). Read-only.
   Returns 1 if a valid 1668-byte Sienna Cichlid PPTable was assembled. */
static int amdgpu_vbios_extract_pptable(u8 *pptable_out, u32 *size_out, int verbose)
{
    const u8 *rom = NULL;
    u32 image_len = 0u;

    if (!amdgpu_vbios_find_image(&rom, &image_len, verbose)) {
        return 0;
    }

    u16 atom_off = *(const u16 *)(rom + 0x48u);

    if (atom_off + VBIOS_ATOM_HEADER_BYTES > image_len ||
        memcmp(rom + atom_off + VBIOS_ATOM_SIGNATURE_OFFSET, "ATOM", VBIOS_ATOM_SIGNATURE_LEN) !=
            0) {
        if (verbose) {
            kprintf("    (VBIOS @ 0x%x has no ATOM signature)\n", atom_off);
        }

        return 0;
    }

    u16 master_data = *(const u16 *)(rom + atom_off + 32u);

    if (master_data + VBIOS_MASTER_DATA_MIN_BYTES > image_len) {
        return 0;
    }

    u8 mfrev = rom[master_data + ATOM_COMMON_HDR_FMT_REV_OFF];
    u8 mcrev = rom[master_data + ATOM_COMMON_HDR_CNT_REV_OFF];
    /* atom_master_list_of_data_tables_v2_1: u16 entries starting at master_data + 4.
       index 2 = smc_dpm_info, index 15 = powerplayinfo. */
    u16 smc_dpm_off =
        *(const u16 *)(rom + master_data + ATOM_COMMON_HDR_SIZE + ATOM_DATA_TBL_SMC_DPM_INFO * 2);
    u16 pp_off =
        *(const u16 *)(rom + master_data + ATOM_COMMON_HDR_SIZE + ATOM_DATA_TBL_POWERPLAYINFO * 2);

    if (verbose) {
        kprintf("    AtomBIOS @ 0x%x | master_data v%u.%u @ 0x%x | smc_dpm=0x%x powerplay=0x%x\n",
                atom_off, mfrev, mcrev, master_data, smc_dpm_off, pp_off);
    }

    if (!pp_off || pp_off + VBIOS_POWERPLAY_MIN_BYTES > image_len) {
        return 0;
    }

    u16 pp_sz = *(const u16 *)(rom + pp_off + 0);
    u8 pfrev = rom[pp_off + ATOM_COMMON_HDR_FMT_REV_OFF];
    u8 pcrev = rom[pp_off + ATOM_COMMON_HDR_CNT_REV_OFF];
    u8 tbl_rev = rom[pp_off + SMU11_PPTABLE_REV_OFF];
    u16 drv_sz = *(const u16 *)(rom + pp_off + 5);
    u16 fmt_id = *(const u16 *)(rom + pp_off + 15);

    if (verbose) {
        kprintf("    powerplayinfo: total=%u B  rev=%u.%u  tbl_rev=%u  drv_hdr=%u B  fmt_id=0x%x\n",
                pp_sz, pfrev, pcrev, tbl_rev, drv_sz, fmt_id);
    }

    if (pfrev != SMU_11_0_7_TABLE_FORMAT_REVISION || fmt_id != VBIOS_SIENNA_FORMAT_ID ||
        drv_sz != SMU_SIENNA_DRV_HDR_SIZE ||
        (u32)pp_off + drv_sz + SMU_SIENNA_PPTABLE_SIZE > image_len) {
        if (verbose) {
            kprintf("    (not Sienna Cichlid PPTable: exp rev=15 fmt=0x80 drv=802)\n");
        }

        return 0;
    }

    memcpy(pptable_out, rom + pp_off + drv_sz, SMU_SIENNA_PPTABLE_SIZE);

    /* Append atom_smc_dpm_info_v4_9 (I2cControllers..BoardReserved, +4 -> PPTable+1344, 292 B). */
    int appended = 0;

    if (smc_dpm_off && smc_dpm_off + VBIOS_SMC_DPM_MIN_BYTES <= image_len) {
        u16 dpm_sz = *(const u16 *)(rom + smc_dpm_off);

        if (dpm_sz > VBIOS_SMC_DPM_HEADER_BYTES && (u32)smc_dpm_off + dpm_sz <= image_len) {
            u32 copy_n = (u32)dpm_sz - VBIOS_SMC_DPM_HEADER_BYTES;

            if (copy_n > SMU_SIENNA_I2C_LEN) {
                copy_n = SMU_SIENNA_I2C_LEN;
            }

            memcpy(pptable_out + SMU_SIENNA_I2C_OFF, rom + smc_dpm_off + VBIOS_SMC_DPM_HEADER_BYTES,
                   copy_n);
            appended = (int)copy_n;
        }
    }

    if (verbose) {
        SiennaPptableSummary summary;
        memcpy(&summary, pptable_out, sizeof summary);
        u16 freq_gfx[16];
        u16 freq_uclk[4];
        u16 freq_fclk[8];
        memcpy(freq_gfx, pptable_out + SMU_SIENNA_FREQ_GFX_OFF, sizeof freq_gfx);
        memcpy(freq_uclk, pptable_out + SMU_SIENNA_FREQ_UCLK_OFF, sizeof freq_uclk);
        memcpy(freq_fclk, pptable_out + SMU_SIENNA_FREQ_FCLK_OFF, sizeof freq_fclk);

        kprintf("    Sienna Cichlid PPTable_t (1668 B, smc_dpm appended=%d B): TGP=%u W\n",
                appended, summary.socket_power_limit_ac);
        kprintf("    Table Clocks: GFX=%u..%u MHz  UCLK=%u..%u MHz  FCLK=%u..%u MHz\n", freq_gfx[0],
                freq_gfx[15] ? freq_gfx[15] : freq_gfx[1], freq_uclk[0], freq_uclk[3], freq_fclk[0],
                freq_fclk[7] ? freq_fclk[7] : freq_fclk[1]);
    }

    if (size_out) {
        *size_out = SMU_SIENNA_PPTABLE_SIZE;
    }

    return 1;
}

static void amdgpu_save_raw_vbios_rom(void)
{
    const u8 *raw_rom = NULL;
    u32 raw_len = 0u;

    if (!amdgpu_vbios_find_image(&raw_rom, &raw_len, 0) || !raw_rom || raw_len == 0u) {
        return;
    }

    FsFile *out_file = NULL;

    if (fs_open("\\vbios.rom", FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE, &out_file) == FS_OK) {
        i64 written = fs_write(out_file, 0, raw_rom, raw_len);

        fs_close(out_file);

        kprintf("  vbios: saved %lld B raw VFCT image to C:\\vbios.rom\n", written);
    }
}

void amdgpu_cmd_vbios(int save_file)
{
    u32 psz = 0;

    int ok = amdgpu_vbios_extract_pptable(s_ppt_tmp, &psz, 1);
    if (ok && save_file && fs_mounted()) {
        FsFile *f = NULL;
        if (fs_open("\\vbios_pp.bin", FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE, &f) == FS_OK) {
            i64 w = fs_write(f, 0, s_ppt_tmp, psz);
            fs_close(f);
            kprintf("  vbios: saved %lld B PPTable_t to C:\\vbios_pp.bin\n", w);
        }
    } else if (save_file && fs_mounted()) {
        amdgpu_save_raw_vbios_rom();
    }

    if (s_fw_imgs[2].loaded && s_fw_imgs[2].va && s_fw_imgs[2].file_size >= 64u) {
        const u8 *smc = (const u8 *)s_fw_imgs[2].va;
        u16 maj = *(const u16 *)(smc + 4), min = *(const u16 *)(smc + 6);
        kprintf("  vbios: loaded SMC blob hdr v%u.%u (%llu B)\n", maj, min, s_fw_imgs[2].file_size);
    }
}

static void boost_log_line(int reset_file, const char *line)
{
    kprintf("%s", line);

    if (!fs_mounted()) {
        return;
    }

    u32 flags = FS_O_CREATE | FS_O_WRITE | (reset_file ? FS_O_TRUNC : 0u);

    FsFile *f = NULL;
    if (fs_open("\\boost.log", flags, &f) == FS_OK) {
        u64 off = reset_file ? 0 : fs_size(f);
        fs_write(f, off, line, kstrlen(line));
        fs_close(f);
    }
}

int s_smu_boost_active = 0;
u32 s_smu_idle_gfx_mhz = 500u;

/* One thread at a time talks to the SMU: a message is three register writes and a polled
   answer, and the sender sleeps while it polls. The owner may enter again. A process that
   is killed while it holds this gives it back in gpu_proc_exit(). */
Thread *s_smu_owner;
struct Process *s_smu_owner_proc;
int s_smu_depth;

int smu_try_enter(void)
{
    Thread *me = g_thread;
    if (s_smu_owner && s_smu_owner != me) {
        return 0;
    }

    s_smu_owner = me;
    s_smu_owner_proc = g_proc;
    s_smu_depth++;
    return 1;
}

u32 s_guard_hot_c = 100u, s_guard_edge_c = 90u; /* limits, 'gpu guard <C>' */
int s_guard_on;                         /* a live context runs under boost and the sensors answer */
int s_guard_started;                    /* the thread exists */
u32 s_guard_lo, s_guard_hi;             /* GFXCLK DPM range, MHz */
u32 s_guard_cap;                        /* highest GFXCLK allowed now; s_guard_hi = no limit */
u32 s_guard_min_sent, s_guard_max_sent; /* soft-min / soft-max the SMU has */
int s_guard_floor_idle; /* the floor is at the idle value because the program rests */
u64 s_guard_last_work;  /* g_ticks of the last GPU call of a program */
u64 s_guard_last_poll;
u32 s_guard_trips;
u16 s_guard_edge_seen, s_guard_hot_seen;

int smu_read_temps(u16 *pwr_out, u16 *edge_out, u16 *hot_out)
{
    if (!s_hw_info.is_navi21) {
        return 0;
    }

    stage_zero_vram(STAGE_SMU_METRICS_OFF, 4096);
    amdgpu_hdp_flush();

    u64 m_mc = stage_mc_addr(STAGE_SMU_METRICS_OFF);
    if (!smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_HI, (u32)(m_mc >> 32), NULL) ||
        !smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_LO, (u32)m_mc, NULL) ||
        !smu_send_msg(SMU_MSG_TRANSFER_SMU2DRAM, SMU_TABLE_SMU_METRICS, NULL)) {
        return 0;
    }

    amdgpu_hdp_invalidate();
    volatile u16 *m16 = (volatile u16 *)(s_stage_cpu + STAGE_SMU_METRICS_OFF);

    if (pwr_out) {
        *pwr_out = m16[SMU_METRICS_AVG_SOCKET_PWR_IDX];
    }

    if (edge_out) {
        *edge_out = m16[SMU_METRICS_TEMP_EDGE_IDX];
    }

    if (hot_out) {
        *hot_out = m16[SMU_METRICS_TEMP_HOTSPOT_IDX];
    }

    return 1;
}

/* mode: 0 = display-safe dynamic DPM (PREFETCHER+GFXCLK+FCLK+SOCCLK+MP0CLK+Thermal+Fan, NO UCLK, NO
   RunDcBtc) Default GFXCLK soft-min = 500 MHz (dynamic boost on load, cool idle) unless MHz
   specified. 1 = minimal GFXCLK-only (no FCLK/SOCCLK/RunDcBtc; capped <= 1800 MHz since sensors
   stay idle) 3 = same as mode 0 with explicit RunDcBtc DPM_UCLK / MEM_VDDCI / MEM_MVDD are
   intentionally never enabled without DCN 3.0 display watermark/vblank handoff. target_gfx_mhz:
   desired GFXCLK soft-min MHz (0 -> 500 MHz dynamic auto-boost, capped <= 2000 MHz). */
void amdgpu_cmd_boost(int mode, u32 target_gfx_mhz)
{
    static char bmsg[256];

    if (!amdgpu_stage_init()) {
        kprintf("  boost: no live AMD GPU available\n");
        return;
    }

    if (!s_hw_info.is_navi21) {
        kprintf("  boost: SMU 11.0.7 boost is Navi 21 only (APU DPM is BIOS-managed)\n");
        return;
    }

    if (!s_psp_booted && ip_r32(HWID_MP1, 0, MP1_C2PMSG_90) == 0) {
        kprintf("  boost: SMU not booted yet -> running pspboot first...\n");

        if (!amdgpu_cmd_pspboot()) {
            return;
        }
    }

    u32 max_safe_pin = (mode == 1) ? 1800u : GUARD_PIN_MAX;
    if (target_gfx_mhz > max_safe_pin) {
        kprintf("  boost: clamping pinned GFXCLK soft-min %u -> %u MHz (thermal safety)\n",
                target_gfx_mhz, max_safe_pin);
        target_gfx_mhz = max_safe_pin;
    }

    u32 psz = 0;
    if (!amdgpu_vbios_extract_pptable(s_ppt_tmp, &psz, 1) || psz != SMU_SIENNA_PPTABLE_SIZE) {
        kprintf("  boost: ABORTED (valid Sienna Cichlid VBIOS PPTable not found in VFCT)\n");
        return;
    }

    u32 ppt_ver = *(const u32 *)(s_ppt_tmp + 0);
    u32 ppt_f0 = *(const u32 *)(s_ppt_tmp + 4);
    u32 ppt_f1 = *(const u32 *)(s_ppt_tmp + 8);
    ksnprintf(bmsg, sizeof bmsg,
              "  boost(mode=%d, gfx_min=%u MHz): PPTable ver=0x%08x FeaturesToRun=0x%08x_%08x\n",
              mode, target_gfx_mhz ? target_gfx_mhz : 500u, ppt_ver, ppt_f1, ppt_f0);
    boost_log_line(1, bmsg);

    /* Match Linux 6.12 smu_smc_hw_setup: set ToolsDramAddr & DramLog before PPTable transfer. */
    stage_zero_vram(STAGE_SMU_TOOLS_OFF, 4096);
    stage_zero_vram(STAGE_SMU_LOG_OFF, 16384);
    stage_zero_vram(STAGE_SMU_PPT_OFF, 4096);
    stage_memcpy_to_vram(STAGE_SMU_PPT_OFF, s_ppt_tmp, SMU_SIENNA_PPTABLE_SIZE);
    amdgpu_hdp_flush();

    u64 tools_mc = stage_mc_addr(STAGE_SMU_TOOLS_OFF);
    u64 log_mc = stage_mc_addr(STAGE_SMU_LOG_OFF);
    u64 ppt_mc = stage_mc_addr(STAGE_SMU_PPT_OFF);

    int r_tools = smu_send_msg(SMU_MSG_SET_TOOLS_DRAM_HI, (u32)(tools_mc >> 32), NULL) &&
                  smu_send_msg(SMU_MSG_SET_TOOLS_DRAM_LO, (u32)tools_mc, NULL);
    int r_log = smu_send_msg(SMU_MSG_SET_SYS_VIRT_HI, (u32)(log_mc >> 32), NULL) &&
                smu_send_msg(SMU_MSG_SET_SYS_VIRT_LO, (u32)log_mc, NULL) &&
                smu_send_msg(SMU_MSG_DRAM_LOG_ADDR_HI, (u32)(log_mc >> 32), NULL) &&
                smu_send_msg(SMU_MSG_DRAM_LOG_ADDR_LO, (u32)log_mc, NULL) &&
                smu_send_msg(SMU_MSG_DRAM_LOG_SET_SIZE, 16384u, NULL);
    ksnprintf(bmsg, sizeof bmsg, "  boost [1/5]: ToolsDram=%d DramLog=%d\n", r_tools, r_log);
    boost_log_line(0, bmsg);

    int r_ppt = smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_HI, (u32)(ppt_mc >> 32), NULL) &&
                smu_send_msg(SMU_MSG_SET_DRIVER_DRAM_LO, (u32)ppt_mc, NULL) &&
                smu_send_msg(SMU_MSG_TRANSFER_DRAM2SMU, SMU_TABLE_PPTABLE, NULL);
    ksnprintf(bmsg, sizeof bmsg, "  boost [2/5]: TransferTableDram2Smu(PPTABLE)=%d\n", r_ppt);
    boost_log_line(0, bmsg);

    if (!r_ppt) {
        return;
    }

    if (mode == 3) {
        boost_log_line(0, "  boost [3/5]: calling RunDcBtc...\n");
        int btc_ok = smu_send_msg(SMU_MSG_RUN_DC_BTC, 0u, NULL);
        ksnprintf(bmsg, sizeof bmsg, "  boost [3/5]: RunDcBtc -> %s\n", btc_ok ? "OK" : "err");
        boost_log_line(0, bmsg);
    } else {
        boost_log_line(0, "  boost [3/5]: RunDcBtc skipped (safe mode)\n");
    }

    /* Build conservative feature mask intersected with VBIOS PPTable_t.FeaturesToRun.
       Never enable DPM_UCLK / MEM_VDDCI / MEM_MVDD without DCN 3.0 watermark/vblank handoff,
       because GDDR6 P-state retraining without DCN coordination stalls display scanout. */
    u32 mask_lo, mask_hi;

    if (mode == 1) {
        mask_lo = (1u << FEATURE_DPM_GFXCLK_BIT) | (1u << FEATURE_PPT_BIT) |
                  (1u << FEATURE_TDC_BIT) | (1u << FEATURE_VR0HOT_BIT) | (1u << FEATURE_FW_CTF_BIT);
        mask_hi = (1u << (FEATURE_FAN_CONTROL_BIT - 32u)) | (1u << (FEATURE_THERMAL_BIT - 32u));
    } else {
        /* Display-safe mask: PREFETCHER | GFXCLK | FCLK | SOCCLK | MP0CLK +
         * PPT/TDC/VR0HOT/CTF/FAN/THERMAL */
        mask_lo = (1u << FEATURE_DPM_PREFETCHER_BIT) | (1u << FEATURE_DPM_GFXCLK_BIT) |
                  (1u << FEATURE_DPM_FCLK_BIT) | (1u << FEATURE_DPM_SOCCLK_BIT) |
                  (1u << FEATURE_DPM_MP0CLK_BIT) | (1u << FEATURE_PPT_BIT) |
                  (1u << FEATURE_TDC_BIT) | (1u << FEATURE_VR0HOT_BIT) | (1u << FEATURE_FW_CTF_BIT);
        mask_hi = (1u << (FEATURE_FAN_CONTROL_BIT - 32u)) | (1u << (FEATURE_THERMAL_BIT - 32u)) |
                  (1u << (FEATURE_GFX_SS_BIT - 32u)) | (1u << (FEATURE_APCC_DFLL_BIT - 32u));
    }

    mask_lo &= ppt_f0;
    mask_hi &= ppt_f1;
    ksnprintf(bmsg, sizeof bmsg,
              "  boost [4/5]: SetAllowedMask 0x%08x_%08x + EnableAllFeatures...\n", mask_hi,
              mask_lo);
    boost_log_line(0, bmsg);

    smu_send_msg(SMU_MSG_SET_ALLOWED_HI, mask_hi, NULL);
    smu_send_msg(SMU_MSG_SET_ALLOWED_LO, mask_lo, NULL);
    int r_en = smu_send_msg(SMU_MSG_ENABLE_ALL_FEATURES, 0u, NULL);
    ksnprintf(bmsg, sizeof bmsg, "  boost [4/5]: EnableAllSmuFeatures -> %d\n", r_en);
    boost_log_line(0, bmsg);

    if (!r_en) {
        return;
    }

    smu_send_msg(SMU_MSG_DISALLOW_GFXOFF, 0u, NULL);
    smu_send_msg(SMU_MSG_SET_WORKLOAD_MASK, 1u << SMU_WORKLOAD_PPLIB_COMPUTE_BIT, NULL);

    u32 lo = 0, hi = 0, n = 0;
    if (mode != 1 && smu_get_dpm_minmax(SMU_PPCLK_FCLK, &lo, &hi, &n) && hi > 800u) {
        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_FCLK << 16) | hi, NULL);
    }

    if (mode != 1 && smu_get_dpm_minmax(SMU_PPCLK_SOCCLK, &lo, &hi, &n) && hi > 600u) {
        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_SOCCLK << 16) | hi, NULL);
    }

    if (smu_get_dpm_minmax(SMU_PPCLK_GFXCLK, &lo, &hi, &n) && hi > 1000u) {
        /* Default to dynamic idle (lo = 500 MHz) so card stays cool at idle and auto-boosts under
         * load! */
        u32 tgt = target_gfx_mhz ? target_gfx_mhz : lo;
        if (tgt < lo) {
            tgt = lo;
        }

        if (tgt > hi) {
            tgt = hi;
        }

        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | tgt, NULL);
        s_smu_idle_gfx_mhz = tgt;
        s_guard_min_sent = tgt; /* the guard pins the floor again at its next reading */
    }

    s_smu_boost_active = 1;
    amdgpu_sleep_ms(60u, &s_smu_boost_active);
    boost_log_line(0, "  boost [5/5]: DPM active! Reading live SmuMetrics...\n");
    amdgpu_cmd_clocks();

    if (target_gfx_mhz > 800u) {
        kprintf("  Tip: GFXCLK soft-min is pinned at %u MHz; run 'gpu freq 500' to return to cool "
                "idle.\n",
                target_gfx_mhz);
    }
}

void amdgpu_cmd_freq(u32 mhz)
{
    if (!amdgpu_stage_init()) {
        kprintf("  freq: no live AMD GPU available\n");
        return;
    }

    if (!s_hw_info.is_navi21) {
        kprintf("  freq: SMU 11.0.7 frequency control is Navi 21 only\n");
        return;
    }

    u32 lo = 0, hi = 0, n = 0;
    if (!smu_get_dpm_minmax(SMU_PPCLK_GFXCLK, &lo, &hi, &n) || !hi) {
        kprintf("  freq: GFXCLK DPM not active yet (run 'gpu boost' first)\n");
        return;
    }

    u16 pwr = 0, edge = 0, hot = 0;
    smu_read_temps(&pwr, &edge, &hot);

    if (hot >= 85u || edge >= 80u) {
        kprintf("  freq: THERMAL GUARD (Edge=%u C Hotspot=%u C) -> dropping GFXCLK soft-min to %u "
                "MHz!\n",
                edge, hot, lo);
        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | lo, NULL);
        amdgpu_sleep_ms(30u, &s_smu_boost_active);
        amdgpu_cmd_clocks();
        return;
    }

    if (mhz > GUARD_PIN_MAX) {
        kprintf("  freq: clamping pinned soft-min %u -> 2000 MHz (thermal safety; DPM boosts above "
                "soft-min on load)\n",
                mhz);
        mhz = GUARD_PIN_MAX;
    }

    if (mhz > 1600u && edge == 0u) {
        kprintf("  freq: REFUSED >1600 MHz because SMU temp sensors are inactive (run 'gpu boost' "
                "instead of 'gfxonly')\n");
        mhz = 1600u;
    }

    if (mhz < lo) {
        mhz = lo;
    }

    if (mhz > hi) {
        mhz = hi;
    }

    int ok = smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | mhz, NULL);
    if (ok) {
        s_smu_idle_gfx_mhz = mhz;
        s_guard_min_sent = mhz;
    }

    amdgpu_sleep_ms(40u, &s_smu_boost_active);
    kprintf("  freq: SetSoftMin(GFXCLK, %u MHz) -> %s\n", mhz, ok ? "OK" : "err");
    amdgpu_cmd_clocks();

    if (mhz > 800u) {
        kprintf("  Tip: run 'gpu freq 500' when done to return to cool idle.\n");
    }
}

/* Temperature guard. 'gpu boost' leaves fan control, thermal throttling and the
   critical-temperature shutdown to the card's firmware. On top of that, while a program
   holds a live context under boost, the thread "gputemp" reads the SMU sensors every two
   seconds. At or above a limit it lowers the highest GFXCLK allowed by 200 MHz per reading
   (SetSoftMax, and the pinned floor with it); GUARD_BACK_C below both limits it raises it
   again the same way. It also takes the pinned floor back to the idle value when the
   program has made no GPU call for three seconds (a chat waiting for input), and pins it
   again at the next call. The guard only ever lowers clocks below what boost set. */
#define SMU_MSG_SET_SOFT_MAX_FREQ 0x1Au
#define GUARD_PIN_MHZ             1900u
#define GUARD_STEP_MHZ            200u
#define GUARD_BACK_C              8u
#define GUARD_POLL_TICKS          (2u * HZ)
#define GUARD_IDLE_TICKS          (3u * HZ)

void gpu_guard_print(void)
{
    kprintf("  Guard: lowers the GPU clock at hotspot %u C or edge %u C, raises it again %u C "
            "below both\n",
            s_guard_hot_c, s_guard_edge_c, GUARD_BACK_C);

    if (!s_guard_on) {
        kprintf("  Guard: off until a program uses the GPU%s\n",
                s_smu_boost_active ? "" : " under 'gpu boost'");
        return;
    }

    if (s_guard_cap < s_guard_hi) {
        kprintf("  Guard: on, clock limited to %u MHz", s_guard_cap);
    } else {
        kprintf("  Guard: on, clock not limited");
    }

    kprintf(", floor %u MHz%s, last reading edge %u C hotspot %u C, limited %u time(s)\n",
            s_guard_min_sent, s_guard_floor_idle ? " (program idle)" : "", s_guard_edge_seen,
            s_guard_hot_seen, s_guard_trips);
}

static void gpu_guard_judge(u32 edge, u32 hot)
{
    static char msg[160];
    u32 was = s_guard_cap;
    s_guard_edge_seen = (u16)edge;
    s_guard_hot_seen = (u16)hot;

    if (hot >= s_guard_hot_c || edge >= s_guard_edge_c) {
        u32 from = s_guard_cap > GUARD_PIN_MHZ ? GUARD_PIN_MHZ : s_guard_cap;
        s_guard_cap = from > s_guard_lo + GUARD_STEP_MHZ ? from - GUARD_STEP_MHZ : s_guard_lo;
    } else if (s_guard_cap < s_guard_hi && hot + GUARD_BACK_C <= s_guard_hot_c &&
               edge + GUARD_BACK_C <= s_guard_edge_c) {
        s_guard_cap += GUARD_STEP_MHZ;

        if (s_guard_cap >= GUARD_PIN_MHZ || s_guard_cap > s_guard_hi) {
            s_guard_cap = s_guard_hi;
        }
    }

    if (was == s_guard_hi && s_guard_cap < was) {
        s_guard_trips++;

        int n = ksnprintf(
            msg, sizeof msg,
            "gpu: hotspot %u C, edge %u C (limits %u/%u): the clock is limited, %u MHz now\n", hot,
            edge, s_guard_hot_c, s_guard_edge_c, s_guard_cap);
        if (n > 0) {
            dmesg_debug(msg, (usize)n < sizeof msg ? (usize)n : sizeof msg - 1);
        }
    } else if (was < s_guard_hi && s_guard_cap == s_guard_hi) {
        int n = ksnprintf(msg, sizeof msg,
                          "gpu: hotspot %u C, edge %u C: the clock limit is lifted\n", hot, edge);
        if (n > 0) {
            dmesg_debug(msg, (usize)n < sizeof msg ? (usize)n : sizeof msg - 1);
        }
    }
}

static void gpu_guard_apply(int idle)
{
    u32 max = s_guard_cap, min = s_smu_idle_gfx_mhz;

    if (!idle) {
        if (min < GUARD_PIN_MHZ) {
            min = GUARD_PIN_MHZ;
        }

        if (min > GUARD_PIN_MAX) {
            min = GUARD_PIN_MAX;
        }
    }

    if (max > s_guard_hi) {
        max = s_guard_hi;
    }

    if (max < s_guard_lo) {
        max = s_guard_lo;
    }

    if (min > max) {
        min = max;
    }

    if (min < s_guard_lo) {
        min = s_guard_lo;
    }

    if (min < s_guard_min_sent &&
        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | min, NULL)) {
        s_guard_min_sent = min;
    }

    if (max != s_guard_max_sent && s_guard_min_sent <= max &&
        smu_send_msg(SMU_MSG_SET_SOFT_MAX_FREQ, (SMU_PPCLK_GFXCLK << 16) | max, NULL)) {
        s_guard_max_sent = max;
    }

    if (min > s_guard_min_sent && min <= s_guard_max_sent &&
        smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | min, NULL)) {
        s_guard_min_sent = min;
    }

    s_guard_floor_idle = idle;
}

static void gpu_guard_thread(void *arg)
{
    (void)arg;
    for (;;) {
        int behind =
            s_guard_on && s_guard_floor_idle && g_ticks - s_guard_last_work < GUARD_IDLE_TICKS;
        if (!behind) {
            sched_sleep(&s_guard_on, s_guard_on ? GUARD_POLL_TICKS : 0);
        }

        if (!s_guard_on) {
            continue;
        }

        if (!smu_try_enter()) {
            sched_sleep(&s_smu_owner, 20);
            continue;
        }

        if (s_guard_on) {
            u64 now = g_ticks;
            if (now - s_guard_last_poll >= GUARD_POLL_TICKS / 2u) {
                u16 pwr = 0, edge = 0, hot = 0;
                s_guard_last_poll = now;

                if (smu_read_temps(&pwr, &edge, &hot) && edge > 0u) {
                    gpu_guard_judge(edge, hot);
                }
            }

            if (s_guard_on) {
                gpu_guard_apply(g_ticks - s_guard_last_work >= GUARD_IDLE_TICKS);
            }
        }

        smu_leave();
    }
}

void gpu_guard_start(void)
{
    if (!s_hw_info.is_navi21) {
        return;
    }

    u16 pwr = 0, edge = 0, hot = 0;
    u32 lo = 0, hi = 0, n = 0;
    smu_enter();

    if (!s_guard_on && smu_read_temps(&pwr, &edge, &hot) && edge > 0u &&
        smu_get_dpm_minmax(SMU_PPCLK_GFXCLK, &lo, &hi, &n) && hi >= 1000u && lo <= hi) {
        s_guard_lo = lo;
        s_guard_hi = hi;
        s_guard_cap = hi;
        s_guard_max_sent = hi;

        if (s_guard_min_sent < lo || s_guard_min_sent > hi) {
            s_guard_min_sent = lo;
        }

        s_guard_last_work = s_guard_last_poll = g_ticks;
        gpu_guard_judge(edge, hot);
        s_guard_on = 1;
        gpu_guard_apply(0);

        if (!s_guard_started &&
            thread_create("gputemp", gpu_guard_thread, NULL, NULL, as_kernel(), 0)) {
            s_guard_started = 1;
        }

        sched_wake(&s_guard_on);
    }

    smu_leave();
}

void gpu_guard_stop(void)
{
    if (!s_hw_info.is_navi21) {
        return;
    }

    smu_enter();

    if (s_guard_on) {
        s_guard_on = 0;
        s_guard_cap = s_guard_hi;
        gpu_guard_apply(1);
        s_guard_floor_idle = 0;
    } else {
        u32 lo = 0, hi = 0, n = 0;
        if (smu_get_dpm_minmax(SMU_PPCLK_GFXCLK, &lo, &hi, &n) && hi > 0) {
            u32 tgt = s_smu_idle_gfx_mhz;
            if (tgt < lo) {
                tgt = lo;
            }

            if (tgt > hi) {
                tgt = hi;
            }

            smu_send_msg(SMU_MSG_SET_SOFT_MIN_FREQ, (SMU_PPCLK_GFXCLK << 16) | tgt, NULL);
        }
    }

    smu_leave();
}
