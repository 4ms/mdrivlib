#pragma once
#include "drivers/stm32xx.h"
#include <cstdint>

// The i.MX8MN's USB OTG1: a ChipIdea dual-role controller (EHCI host, its own device controller) with an
// integrated PHY (the "USBNC" registers above the controller's). Mirrors stm32mp2's Usb3DR (drivers/usb3dr.hh).
//
// init_clocks() must come before anything reads or writes the controller: with its clock gate off, an access
// never completes, and hangs the bus master that made it (seen with the debugger's AHB port).
// init() then resets the controller and puts it in the given role. After it, a device (drivers/usb_pcd.h) or host
// driver can program it.
//
// The clocks are as Linux's imx8mn.dtsi and U-Boot set them: USB_BUS (the controller's AHB) from SYS_PLL2_500M,
// USB_CORE_REF and USB_PHY_REF from SYS_PLL1_100M. The power domain (GPC PGC OTG1) is already on after TF-A.
//
// The controller is a DMA master: its queue heads, transfer descriptors and data buffers are in memory, which it
// sees at the same addresses as the cores (DDR, not the M7's TCMs).

namespace mdrivlib
{

struct UsbOtg1 {
	enum class Role { Device, Host };

	static void init_clocks() {
		CCM->ROOT[UsbBusRoot].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(1);
		CCM->ROOT[UsbCoreRefRoot].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(1);
		CCM->ROOT[UsbPhyRefRoot].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(1);

		// The gate has a 2-bit setting per RDC domain, and a write only changes the writer's own (the A53s are
		// domain 0, the M7 domain 1). The clock runs if any domain needs it.
		CCM->CCGR[UsbCcgr].CCGR_SET = 0x3333;
		__DSB();
	}

	static void init(Role role) {
		init_clocks();

		auto *usb = USB_OTG1;

		// Stop and reset the controller
		usb->USBCMD = usb->USBCMD & ~USB_USBCMD_RS_MASK;
		usb->USBCMD = usb->USBCMD | USB_USBCMD_RST_MASK;
		while (usb->USBCMD & USB_USBCMD_RST_MASK)
			;

		// As Linux's usbmisc_imx7d_init(): no over-current input (the EVK's device tree: disable-over-current), and
		// the SoC's non-burst setting
		USBNC->OTG1_CTRL1 = USBNC->OTG1_CTRL1 | USBNC_OTG1_CTRL1_OVER_CUR_DIS_MASK | NonBurstSetting;

		// PHY tuning, as the EVK's device tree (samsung,picophy-pre-emp-curr-control = 3,
		// samsung,picophy-dc-vol-level-adjust = 7)
		USBNC->OTG1_PHY_CFG1 = (USBNC->OTG1_PHY_CFG1 & ~(TxPreEmpAmpTuneMask | TxVrefTuneMask)) |
							   (3u << TxPreEmpAmpTuneShift) | (7u << TxVrefTuneShift);

		// Keep the PHY's clock running
		usb->PORTSC1 = usb->PORTSC1 & ~USB_PORTSC1_PHCD_MASK;

		if (role == Role::Device) {
			// Device mode, with Setup Lockout off (setup packets are read with the tripwire, USBCMD.SUTW)
			usb->USBMODE = USB_USBMODE_CM(2) | USB_USBMODE_SLOM_MASK;
		} else {
			usb->USBMODE = USB_USBMODE_CM(3);
		}
	}

	static void deinit() {
		auto *usb = USB_OTG1;
		usb->USBCMD = usb->USBCMD & ~USB_USBCMD_RS_MASK;
		usb->USBINTR = 0;
		usb->USBCMD = usb->USBCMD | USB_USBCMD_RST_MASK;
		while (usb->USBCMD & USB_USBCMD_RST_MASK)
			;
	}

	// VBUS, as the PHY sees it. Needs init_clocks().
	static bool vbus_valid() {
		return USBNC->OTG1_PHY_STATUS & USBNC_OTG1_PHY_STATUS_VBUS_VLD_MASK;
	}

	// For when something else (a USB-C controller) decides that VBUS is present: the PHY's VBUS-valid comes from
	// here instead of its comparator
	static void set_vbus_valid(bool valid) {
		auto cfg2 = USBNC->OTG1_PHY_CFG2 | USBNC_OTG1_PHY_CFG2_VBUSVLDEXTSEL0_MASK;
		if (valid)
			cfg2 |= USBNC_OTG1_PHY_CFG2_VBUSVLDEXT_MASK;
		else
			cfg2 &= ~USBNC_OTG1_PHY_CFG2_VBUSVLDEXT_MASK;
		USBNC->OTG1_PHY_CFG2 = cfg2;
	}

	// Back to the PHY's own VBUS comparator
	static void use_vbus_comparator() {
		USBNC->OTG1_PHY_CFG2 = USBNC->OTG1_PHY_CFG2 & ~USBNC_OTG1_PHY_CFG2_VBUSVLDEXTSEL0_MASK;
	}

private:
	// CCM clock roots (CCM_TARGET_ROOTn: offset 0x8000 + n * 0x80) and gate
	static constexpr unsigned UsbBusRoot = 23;		// 0x8b80
	static constexpr unsigned UsbCoreRefRoot = 98;	// 0xb100
	static constexpr unsigned UsbPhyRefRoot = 99;	// 0xb180
	static constexpr unsigned UsbCcgr = 77;

	// Not in the device header (Linux: MX6_BM_NON_BURST_SETTING, MX7D_USB_OTG_PHY_CFG1's tuning fields)
	static constexpr uint32_t NonBurstSetting = 1u << 1;
	static constexpr uint32_t TxPreEmpAmpTuneShift = 28;
	static constexpr uint32_t TxPreEmpAmpTuneMask = 3u << TxPreEmpAmpTuneShift;
	static constexpr uint32_t TxVrefTuneShift = 20;
	static constexpr uint32_t TxVrefTuneMask = 0xFu << TxVrefTuneShift;
};

} // namespace mdrivlib
