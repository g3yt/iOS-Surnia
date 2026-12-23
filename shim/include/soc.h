/*
 * MSM8916 (Snapdragon 410) physical addresses used by the surnia shim.
 *
 * Every address here was checked against mainline Linux
 * (arch/arm64/boot/dts/qcom/msm8916.dtsi, pm8916.dtsi, the mdp5/spmi/pon
 * drivers) or, where mainline does not describe the block, against
 * Qualcomm's downstream LK/3.10 kernel for msm8916. The source is noted
 * next to each group. See docs/ANALYSIS.md, "Verified hardware facts".
 */
#ifndef SURNIA_SOC_H
#define SURNIA_SOC_H

/* DRAM: 1 GiB at 0x80000000 on surnia (LK patches the real size into /memory). */
#define DRAM_BASE               0x80000000u
#define DRAM_END                0xC0000000u

/* MPM2 PS_HOLD (mainline: restart@4ab000, qcom,pshold). Writing 0 drops PS_HOLD. */
#define MSM_PSHOLD              0x004AB000u

/* Shared IMEM restart reason (downstream LK: MSM_SHARED_IMEM_BASE + 0x65C). */
#define MSM_IMEM_BASE           0x08600000u
#define MSM_RESTART_REASON      (MSM_IMEM_BASE + 0x65Cu)
#define RESTART_REASON_BOOTLOADER 0x77665500u   /* LK: FASTBOOT_MODE */
#define RESTART_REASON_RECOVERY   0x77665502u   /* LK: RECOVERY_MODE */

/* APSS watchdog (downstream: qcom,wdt@b017000). */
#define APSS_WDT_BASE           0x0B017000u
#define APSS_WDT_RST            (APSS_WDT_BASE + 0x04u)
#define APSS_WDT_EN             (APSS_WDT_BASE + 0x08u)
#define APSS_WDT_BARK_TIME      (APSS_WDT_BASE + 0x10u)   /* msm_watchdog_v2.c WDT0_BARK_TIME */
#define APSS_WDT_BITE_TIME      (APSS_WDT_BASE + 0x14u)   /* WDT0_BITE_TIME */
#define APSS_WDT_HZ             32768u                    /* sleep clock */
#define APSS_WDT_MAX_S          30u                       /* keep ticks below 2^20 */

/* QGIC2 (GICv2), msm8916.dtsi intc: distributor + CPU interface. */
#define GICD_BASE               0x0B000000u
#define GICC_BASE               0x0B002000u
#define GICD_CTLR               0x000u
#define GICD_TYPER              0x004u
#define GICD_ICENABLER(n)       (0x180u + 4u * (n))
#define GICD_SGIR               0xF00u    /* software interrupts: targets << 16 | ID */
#define GICC_CTLR               0x000u

/* TLMM (mainline: pinctrl@1000000; io_reg = 0x4 + 0x1000 * gpio, in_bit = 0). */
#define TLMM_BASE               0x01000000u
#define TLMM_GPIO_CFG(n)        (TLMM_BASE + 0x1000u * (n))   /* [1:0] pull, [5:2] func, [8:6] drive, 9 OE */
#define TLMM_GPIO_IN_OUT(n)     (TLMM_BASE + 0x1000u * (n) + 0x4u)
#define TLMM_SDC2_HDRV_PULL     (TLMM_BASE + 0x109000u)       /* pinctrl-msm8916.c SDC_PINGROUP */
#define TLMM_SDC1_HDRV_PULL     (TLMM_BASE + 0x10A000u)
#define SURNIA_SD_CD_GPIO       25u                           /* stock DT cd-gpios <&msm_gpio 25 1>, active low */
#define SURNIA_GPIO_VOL_UP      107u          /* msm8916-motorola-common.dtsi, active low */
/* Touchscreen (stock surnia DT synaptics_dsx_i2c@20 on i2c@78b6000): reset and
 * attention (interrupt) lines, both active low; the bus pins are GPIO 6 (SDA)
 * and 7 (SCL), function 3 (pmx_i2c_0). */
#define SURNIA_TS_RESET_GPIO    20u
#define SURNIA_TS_ATTN_GPIO     21u
#define SURNIA_TS_SDA_GPIO      6u
#define SURNIA_TS_SCL_GPIO      7u
#define SURNIA_TS_I2C_FUNC      3u
#define SURNIA_TS_I2C_ADDR      0x20u

/* GCC clock branch control (mainline gcc-msm8916.c). Bit 31 = CLK_OFF. */
#define GCC_BASE                0x01800000u
#define GCC_MDSS_AHB_CBCR       (GCC_BASE + 0x4D07Cu)
#define GCC_MDSS_AXI_CBCR       (GCC_BASE + 0x4D080u)
#define GCC_MDSS_MDP_CBCR       (GCC_BASE + 0x4D088u)
/* mdp_clk_src RCG CFG (cmd_rcgr 0x4d014 + 4): bits 0-4 2*div-1, 8-10 source (gcc-msm8916.c). */
#define GCC_MDP_CFG_RCGR        (GCC_BASE + 0x4D018u)
#define GCC_CBCR_CLK_OFF        (1u << 31)
/* SDCC (gcc-msm8916.c): BCR, apps RCG (CMD, CFG, M, N, D), apps and AHB branches. */
#define GCC_SDCC1_BCR           (GCC_BASE + 0x42000u)
#define GCC_SDCC1_APPS_CMD_RCGR (GCC_BASE + 0x42004u)
#define GCC_SDCC1_APPS_CBCR     (GCC_BASE + 0x42018u)
#define GCC_SDCC1_AHB_CBCR      (GCC_BASE + 0x4201Cu)
#define GCC_SDCC2_BCR           (GCC_BASE + 0x43000u)
#define GCC_SDCC2_APPS_CMD_RCGR (GCC_BASE + 0x43004u)
#define GCC_SDCC2_APPS_CBCR     (GCC_BASE + 0x43018u)
#define GCC_SDCC2_AHB_CBCR      (GCC_BASE + 0x4301Cu)
/* BLSP1 (gcc-msm8916.c): the AHB clock is voted in APCS_CLOCK_BRANCH_ENA_VOTE
 * bit 10; QUP2's I2C core clock has its own RCG (19.2 MHz XO or GPLL0/16)
 * and branch. */
#define GCC_BLSP1_AHB_CBCR      (GCC_BASE + 0x01008u)
#define GCC_BLSP1_QUP2_I2C_CMD_RCGR (GCC_BASE + 0x03000u)
#define GCC_BLSP1_QUP2_I2C_CFG_RCGR (GCC_BASE + 0x03004u)
#define GCC_BLSP1_QUP2_I2C_CBCR (GCC_BASE + 0x03010u)
#define GCC_APCS_CLOCK_BRANCH_ENA_VOTE (GCC_BASE + 0x45004u)
#define GCC_VOTE_BLSP1_AHB      (1u << 10)
#define GCC_RCG_UPDATE          (1u << 0)     /* CMD_RCGR */
#define GCC_RCG_ROOT_OFF        (1u << 31)

/* BLSP1 QUP2 (stock DT i2c@78b6000, qcom,i2c-msm-v2; GIC SPI 96). */
#define BLSP1_QUP2_BASE         0x078B6000u
/* BLSP1 QUP1 (stock DT i2c@78b5000): the backlight's bus. Its I2C core
 * clock: RCG at 0x0200C, branch at 0x02008 (gcc-msm8916.c). */
#define BLSP1_QUP1_BASE         0x078B5000u
#define GCC_BLSP1_QUP1_I2C_CMD_RCGR (GCC_BASE + 0x0200Cu)
#define GCC_BLSP1_QUP1_I2C_CBCR (GCC_BASE + 0x02008u)

/* Backlight: a ROHM BD65B60 LED driver at 0x64 on QUP1 (stock DT
 * i2c@78b5000/bd65b60@64, "wled:backlight"; pmx_i2c_1: GPIO 2 and 3,
 * function 3), its reset line GPIO 36, which the bootloader holds high. */
#define SURNIA_BL_I2C_ADDR      0x64u
#define SURNIA_BL_SDA_GPIO      2u
#define SURNIA_BL_SCL_GPIO      3u
#define SURNIA_BL_I2C_FUNC      3u

/* Battery: BLSP1 QUP4 (stock DT i2c@78b8000; gcc-msm8916.c blsp1_qup4_i2c:
 * RCG 0x05000, branch 0x05020), SDA/SCL on GPIO 14/15 function 2 (stock
 * pmx_i2c_4). A Maxim MAX17050 fuel gauge at 0x36 (10 mOhm sense
 * resistor) and a Fairchild FAN54046 charger at 0x6b. */
#define BLSP1_QUP4_BASE         0x078B8000u
#define GCC_BLSP1_QUP4_I2C_CMD_RCGR (GCC_BASE + 0x05000u)
#define GCC_BLSP1_QUP4_I2C_CBCR (GCC_BASE + 0x05020u)
#define SURNIA_BAT_SDA_GPIO     14u
#define SURNIA_BAT_SCL_GPIO     15u
#define SURNIA_BAT_I2C_FUNC     2u
#define SURNIA_FG_I2C_ADDR      0x36u
#define SURNIA_CHG_I2C_ADDR     0x6Bu

/* Shared memory with the RPM (stock DT /soc/qcom,smem@86300000): the main
 * SMEM region, the RPM message RAM (its "aux-mem1"; SMEM items whose
 * aux_base names it live there) and the APCS IPC register whose bit 0 rings
 * the RPM's SMD edge (qcom,smd-rpm: edge 15, irq-bitmask 1). */
#define SMEM_BASE               0x86300000u
#define SMEM_SIZE               0x00100000u
#define RPM_MSG_RAM_BASE        0x00060000u
#define RPM_MSG_RAM_SIZE        0x00008000u
#define APCS_IPC_INTERRUPT      0x0B011008u
#define APCS_IPC_RPM_BIT        (1u << 0)

/* SDHCI-MSM v4 (mainline msm8916.dtsi sdhc_1/sdhc_2: "hc" and "core" regions). */
#define SDHC1_CORE              0x07824000u
#define SDHC1_HC                0x07824900u
#define SDHC2_CORE              0x07864000u
#define SDHC2_HC                0x07864900u

/* MDSS / MDP5 v1.6 (mainline: mdss@1a00000, mdp@1a01000, mdp5_cfg.c msm8x16_config). */
#define MDP_BASE                0x01A01000u
#define MDP_HW_VERSION          (MDP_BASE + 0x0u)
#define MDP_CTL0                (MDP_BASE + 0x01000u)
/* Interrupts (mdp5.xml.h): INTF1 underrun is bit 26 of STATUS. */
#define MDP_INTR_EN             (MDP_BASE + 0x010u)
#define MDP_INTR_STATUS         (MDP_BASE + 0x014u)
#define MDP_INTR_CLEAR          (MDP_BASE + 0x018u)
#define MDP_IRQ_INTF1_UNDER_RUN (1u << 26)
#define MDP_CTL_LAYER0          0x000u
#define MDP_CTL_OP              0x014u
#define MDP_CTL_OP_CMD_MODE     (1u << 17)
#define MDP_CTL_FLUSH           0x018u
#define MDP_CTL_START           0x01Cu
/* CTL_FLUSH bits per source pipe (mainline mdp5.xml.h). */
#define MDP_FLUSH_VIG0          (1u << 0)
#define MDP_FLUSH_RGB0          (1u << 3)
#define MDP_FLUSH_RGB1          (1u << 4)
#define MDP_FLUSH_DMA0          (1u << 11)
#define MDP_PIPE_VIG0           (MDP_BASE + 0x04000u)
#define MDP_PIPE_RGB0           (MDP_BASE + 0x14000u)
#define MDP_PIPE_RGB1           (MDP_BASE + 0x16000u)
#define MDP_PIPE_DMA0           (MDP_BASE + 0x24000u)
#define MDP_INTF1               (MDP_BASE + 0x6A800u)
#define MDP_INTF_TIMING_ENGINE_EN 0x000u
#define MDP_INTF_FRAME_LINE_COUNT_EN 0x0A8u   /* bit 0 frame, bit 1 line counter */
#define MDP_INTF_FRAME_COUNT    0x0ACu
#define MDP_INTF_LINE_COUNT     0x0B0u
#define MDP_INTF_HSYNC_CTL      0x008u          /* clocks a line in bits 16-31 */
#define MDP_INTF_VSYNC_PERIOD_F0 0x00Cu         /* clocks a frame */

/* SSPP register offsets (mdp5.xml). */
#define SSPP_SRC_SIZE           0x000u
#define SSPP_SRC_IMG_SIZE       0x004u
#define SSPP_SRC_XY             0x008u
#define SSPP_OUT_SIZE           0x00Cu
#define SSPP_OUT_XY             0x010u
#define SSPP_SRC0_ADDR          0x014u
#define SSPP_SRC_STRIDE_A       0x024u
#define SSPP_SRC_FORMAT         0x030u
#define SSPP_SRC_UNPACK         0x034u
#define SSPP_SRC_OP_MODE        0x038u
#define SSPP_FETCH_CONFIG       0x048u
#define SSPP_REQPRIO_FIFO_WM_0  0x050u
#define SSPP_REQPRIO_FIFO_WM_1  0x054u
#define SSPP_REQPRIO_FIFO_WM_2  0x058u
#define SSPP_SRC_ADDR_SW_STATUS 0x070u
#define SSPP_DECIMATION         0x0B4u
/* VIG pipes only (msm8x16: only VIG0 has MDP_PIPE_CAP_SCALE and _CSC). */
#define SSPP_VIG_OP_MODE        0x200u
#define SSPP_VIG_OP_MODE_CSC_1_EN (1u << 17)
/* CSC_1_EN plus the CSC source (bit 18) and destination (19) formats, 1 = YUV. */
#define SSPP_VIG_OP_MODE_CSC_ALL (7u << 17)
#define SSPP_SCALE_CONFIG       0x204u
#define SSPP_SCALE_PHASE_STEP_X 0x210u
#define SSPP_SCALE_PHASE_STEP_Y 0x214u
#define SSPP_SCALE_CR_PHASE_STEP_X 0x218u
#define SSPP_SCALE_CR_PHASE_STEP_Y 0x21Cu
#define SSPP_SCALE_INIT_PHASE_X 0x220u
#define SSPP_SCALE_INIT_PHASE_Y 0x224u
/* SCALE_CONFIG: X/Y enable; per-component filters (0 nearest, 1 bilinear,
 * 2 PCMN, 3 CA) at bits 8/10 (component 0), 12/14 (1 and 2), 16/18 (3). */
#define SSPP_SCALE_X_EN         (1u << 0)
#define SSPP_SCALE_Y_EN         (1u << 1)
#define SSPP_SCALE_FILTERS(f)   ((f) << 8 | (f) << 10 | (f) << 12 | (f) << 14 | (f) << 16 | (f) << 18)
#define SSPP_FILTER_BIL         1u
#define SSPP_FILTER_PCMN        2u

/* CTL_FLUSH: layer mixer 0. CTL LAYER stage fields: VIG0 bits 0-2, RGB0 9-11. */
#define MDP_FLUSH_LM0           (1u << 6)
/* The CTL's own registers (LAYER): without it a new LAYER value never
 * applies (mainline mdp5_ctl_commit adds it after mdp5_ctl_blend). */
#define MDP_FLUSH_CTL           (1u << 17)

/* Shared memory pool (SMP): 8 blocks of 8 KiB on msm8x16. Block i belongs
 * to the client in byte i % 3 of ALLOC_W/R register i / 3. Clients:
 * VIG0 1, DMA0 4, RGB0 7, RGB1 8 (mdp5_cfg.c msm8x16_config). 0 = free. */
#define MDP_SMP_ALLOC_W(i)      (MDP_BASE + 0x080u + 4u * (i))
#define MDP_SMP_ALLOC_R(i)      (MDP_BASE + 0x130u + 4u * (i))
#define MDP_SMP_BLOCKS          8u
#define MDP_SMP_BLOCK_SIZE      8192u

/* SPMI PMIC arbiter v2 (mainline: spmi@200f000, qcom,ee = 0). */
#define SPMI_CORE               0x0200F000u
#define SPMI_CORE_SIZE          0x1000u
#define SPMI_CHNLS              0x02400000u
#define SPMI_OBSRVR             0x02C00000u
#define SPMI_CNFG               0x0200A000u
#define SPMI_APPS_EE            0u

/* PM8916 (mainline pm8916.dtsi): USID 0 has PON at 0x800, USID 1 has the vibrator at 0xc000. */
#define PM8916_SID_0            0u
#define PM8916_SID_1            1u
#define PON_BASE                0x0800u
#define PON_RT_STS              (PON_BASE + 0x10u)
#define PON_KPDPWR_N_SET        (1u << 0)
#define PON_RESIN_N_SET         (1u << 1)      /* RESIN = Volume Down on surnia */
#define PON_PS_HOLD_RST_CTL     (PON_BASE + 0x5Au)
#define PON_PS_HOLD_RST_CTL2    (PON_BASE + 0x5Bu)
#define PON_PS_HOLD_ENABLE      (1u << 7)
#define PON_PS_HOLD_TYPE_MASK   0x0Fu
#define PON_PS_HOLD_WARM_RESET  1u
/*
 * Power-key (KPDPWR) stage-2 reset, done by the PMIC itself: works even when
 * the CPU or the bus is hung (qpnp-power-on.c register map).
 */
/* The PMIC's own watchdog (qpnp-power-on.c), used by unattended stress tests:
 * it resets the phone even when both cores are dead. Seconds; then PET. */
#define PON_WD_S1_TIMER         (PON_BASE + 0x54u)
#define PON_WD_S2_TIMER         (PON_BASE + 0x55u)
#define PON_WD_S2_CNTL          (PON_BASE + 0x56u)  /* [3:0] reset type */
#define PON_WD_S2_CNTL2         (PON_BASE + 0x57u)  /* bit 7: enable */
#define PON_WD_PET              (PON_BASE + 0x58u)
#define PON_KPDPWR_S1_TIMER     (PON_BASE + 0x40u)  /* [3:0] index into s1 delays */
#define PON_KPDPWR_S2_TIMER     (PON_BASE + 0x41u)  /* [2:0] index into s2 delays */
#define PON_KPDPWR_S2_CNTL      (PON_BASE + 0x42u)  /* [3:0] reset type */
#define PON_KPDPWR_S2_CNTL2     (PON_BASE + 0x43u)  /* bit 7: S2 reset enable */
#define PON_S2_ENABLE           (1u << 7)
#define PON_S1_6720MS           14u   /* {0,32,56,80,138,184,272,408,608,904,1352,2048,3072,4480,6720,10256} */
#define PON_S2_2000MS           7u    /* {0,10,50,100,250,500,1000,2000} */
#define PON_RESET_WARM          1u
#define PON_RESET_SHUTDOWN      4u
#define PON_RESET_HARD          7u
#define PON_PS_HOLD_HARD_RESET  7u
/* PM8916 USID 1 LDOs (qcom_spmi-regulator.c pm8916_regulators): SD card VDD = L11, SD I/O = L12. */
#define PM8916_L11_BASE         0x4A00u
#define PM8916_L12_BASE         0x4B00u
#define PM8916_L16_BASE         0x4F00u   /* touchscreen VDD (stock DT touch_vdd-supply, 3.1 V) */
#define SPMI_REG_TYPE           0x04u
#define SPMI_REG_SUBTYPE        0x05u
#define SPMI_REG_VOLTAGE_SET    0x41u
#define SPMI_REG_ENABLE         0x46u     /* bit 7 */
#define VIB_BASE                0xC000u
#define VIB_DRV                 (VIB_BASE + 0x41u)  /* [4:0] = mV / 100, 1200..3100 mV */
#define VIB_EN                  (VIB_BASE + 0x46u)  /* bit 7 */

#endif
