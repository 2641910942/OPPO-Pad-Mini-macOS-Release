# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The memory XNU takes below 4 GiB must not belong to the firmware.

DarwinBoot lists what the boot loader calls free; the kernel takes those runs less `owned_memory_outside_reserved` of board.toml.
Newer GBL builds call firmware memory free as well, so that list has to name every region that the stock device tree keeps from Linux.
"""
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20

# /reserved-memory of the live device tree of stock Android (OPD2515, 16.0.8.310(CN01)): every enabled region at a fixed address below
# 4 GiB. Left out: the regions with status "disabled" (qdss, dsm, mpss: there is no modem) and the two marked "reusable" without "no-map"
# (trust_ui_vm, oem_vm: ordinary memory until such a guest is started, which macOS never does).
FIRMWARE = {
    "gunyah_hyp_region": (0x80000000, 0x80e00000),
    "reserved_region": (0x80e00000, 0x81200000),
    "cpucp_region": (0x81200000, 0x81300000),
    "pdp_region": (0x81300000, 0x81400000),
    "xbl_dtlog_region": (0x81a00000, 0x81a60000),
    "aop_image_region": (0x81c00000, 0x81c60000),
    "aop_cmd_db_region": (0x81c60000, 0x81c80000),
    "aop_config_region": (0x81c80000, 0x81ca0000),
    "tme_crash_dump_region": (0x81ca0000, 0x81ce0000),
    "tme_log_region": (0x81ce0000, 0x81ce4000),
    "uefi_log_region": (0x81ce4000, 0x81cf4000),
    "secdata_apss_region": (0x81cff000, 0x81d00000),
    "smem_region": (0x81d00000, 0x81f00000),
    "pdp_ns_shared_region": (0x81f00000, 0x82000000),
    "cpucp_scandump_region": (0x82000000, 0x82380000),
    "adsp_mhi_region": (0x82380000, 0x823a0000),
    "soccp_sdi_region": (0x823a0000, 0x823e0000),
    "pmic_minii_dump_region": (0x823e0000, 0x82460000),
    "qup_fw_region": (0x82460000, 0x82478000),
    "pvm_fw_region": (0x824a0000, 0x825a0000),
    "hyp_mem_database_region": (0x825a0000, 0x82600000),
    "tz_stat_region": (0x82700000, 0x82800000),
    "q6_mpss_dtb_region": (0x99500000, 0x99580000),
    "ipa_fw_region": (0x99580000, 0x99590000),
    "ipa_gsi_region": (0x99590000, 0x9959a000),
    "gpu_microcode_region": (0x9959a000, 0x9959c000),
    "wpss_region": (0x99f00000, 0x9b800000),
    "camera_region": (0x9b800000, 0x9c000000),
    "camera_2_region": (0x9c000000, 0x9c800000),
    "video_region": (0x9c800000, 0x9d000000),
    "cvp_region": (0x9d000000, 0x9d700000),
    "cdsp_region": (0x9d700000, 0x9f000000),
    "q6_cdsp_dtb_region": (0x9f000000, 0x9f080000),
    "q6_adsp_dtb_region": (0x9f080000, 0x9f100000),
    "adspslpi_region": (0x9f100000, 0xa3c00000),
    "dcp_dtb_region": (0xa4080000, 0xa4100000),
    "dcp_region": (0xa4100000, 0xa4400000),
    "soccp_region": (0xa4400000, 0xa4a00000),
    "soccp_dtb_region": (0xa4a00000, 0xa4a40000),
    "device_info_mem": (0xa7f00000, 0xa7f08000),
    "xbl_ramdump_region": (0xb8000000, 0xb81c0000),
    "hwfence-shmem": (0xd4e23000, 0xd5100000),
    "hypervisor_extended_heap_region": (0xd63d0000, 0xd6bd0000),
    "wlan_msa_region": (0xd6e00000, 0xd7a00000),
    "global_sync_region": (0xd7a00000, 0xd7c00000),
    "tz_merged_region": (0xd8000000, 0xdba00000),
    "splash_region": (0xfc800000, 0xff300000),
    "llcc_lpi_region": (0xff800000, 0xffe00000),
    "ncc_sam_region": (0xffe00000, 0x100000000),
}

# /memory of the same device tree, below 4 GiB: what the boot loader gives stock Android as memory at all. The gaps belong to somebody else.
STOCK_MEMORY = [
    (0x81960000, 0x81a00000), (0x81a60000, 0x81c00000), (0x81cf4000, 0x81cff000), (0x82478000, 0x824a0000), (0x82600000, 0x82700000),
    (0x82800000, 0x99500000), (0x9959c000, 0x99f00000), (0xa3c00000, 0xa4080000), (0xa4a40000, 0xb8000000), (0xb81c0000, 0xd4e23000),
    (0xd5100000, 0xd63d0000), (0xd7c00000, 0xd8000000), (0xe1b50000, 0xff800000),
]

# /chosen darwinboot-memory-outside as read on a tablet with GBL 6.3.226 (12 GB): what that boot loader calls free outside the managed bank.
LOADER_6_3 = [
    (0x80000000, 0x81240000), (0x81300000, 0x81400000), (0x81960000, 0x81c00000), (0x81ca0000, 0x81ce4000), (0x81cf4000, 0x81d00000),
    (0x82000000, 0x825a0000), (0x82600000, 0x8aa00000), (0xa4e00000, 0xa7601000), (0xa7602000, 0xa7605000), (0xa760d000, 0xb8000000),
    (0xb81c0000, 0xd0791000), (0xd07b2000, 0xd0895000), (0xd08a6000, 0xd1ce5000), (0xd1cf4000, 0xd1d91000), (0xd1d99000, 0xd45fa000),
    (0xd4603000, 0xd4665000), (0xd466d000, 0xd4b27000), (0xd4b9f000, 0xd63d0000), (0xd6e00000, 0xd8029000), (0xe1b50000, 0x100000000),
    (0x880000000, 0x880004000),
]


DRAM_BASE = 0x80000000


def board():
    return tomllib.loads((ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8"))


def kept():
    pairs = []
    for item in board()["payload"]["adt"]["owned_memory_outside_reserved"]:
        base, _, size = item.partition(":")
        pairs.append((int(base, 0), int(base, 0) + int(size, 0)))
    return pairs


def less(runs, cuts):
    """What is left of `runs` without `cuts`, as arm_vm_outside_add() of the kernel does it."""
    for low, high in cuts:
        rest = []
        for start, end in runs:
            if high <= start or low >= end:
                rest.append((start, end))
                continue
            if start < low:
                rest.append((start, low))
            if high < end:
                rest.append((high, end))
        runs = rest
    return runs


def taken(runs):
    """What the kernel takes: arm_vm_outside_init() leaves runs beyond `dram_size` alone, then the list of board.toml is cut out."""
    top = DRAM_BASE + int(board()["payload"]["dram_size"], 0)
    return less([(start, end) for start, end in runs if start >= DRAM_BASE and end <= top], kept())


def shared(runs, region):
    return sum(max(0, min(end, region[1]) - max(start, region[0])) for start, end in runs)


class FirmwareMemory(unittest.TestCase):
    def test_every_firmware_region_is_kept_out(self):
        """Whatever a boot loader calls free: no page of these regions is the kernel's."""
        for name, region in FIRMWARE.items():
            with self.subTest(name):
                self.assertEqual(less([region], kept()), [], f"{name} is not in owned_memory_outside_reserved")

    def test_newer_boot_loader(self):
        """With the list of GBL 6.3.226 nothing of the firmware is taken, and more than 1.3 GiB of ordinary memory still is."""
        runs = taken(LOADER_6_3)
        self.assertEqual({n: shared(runs, r) for n, r in FIRMWARE.items() if shared(runs, r)}, {})
        self.assertGreater(sum(end - start for start, end in runs), 1330 * MIB)

    def test_only_memory_of_stock_android(self):
        """Even if a boot loader called everything below 4 GiB free: what is left lies within the memory that stock Android gets."""
        self.assertEqual(less(less([(DRAM_BASE, 1 << 32)], kept()), STOCK_MEMORY), [])

    def test_runs_fit_the_kernels_table(self):
        """arm_vm_outside_table has room for 64 runs; every region that is cut out can make one run more."""
        self.assertLessEqual(len(taken(LOADER_6_3)), 64)

    def test_whole_pages(self):
        for start, end in kept():
            self.assertEqual((start % 4096, end % 4096), (0, 0))
            self.assertLess(start, end)


if __name__ == "__main__":
    unittest.main()
