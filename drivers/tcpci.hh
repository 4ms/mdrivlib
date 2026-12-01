#pragma once
#include "drivers/i2c.hh"
#include <cstdint>
#include <cstdio>

namespace mdrivlib
{

// #define TCPCI_PRINTF printf
#if !defined(TCPCI_PRINTF)
#define TCPCI_PRINTF(...)
#endif

// A USB Type-C Port Controller with the standard register interface (USB Type-C Port Controller Interface
// Specification, "TCPCI"), such as NXP's PTN5110: it detects what's attached to the CC pins and switches VBUS (its
// EN_SRC/EN_SNK outputs drive the power switches). Polled over I2C. No USB Power Delivery.
//
// Like the FUSB302 driver (drivers/fusb302.hh), process() runs the attach state machine, and get_state() says which
// data role to take: AsHost when a device (presenting Rd) is attached and we source VBUS, AsDevice when a host
// (presenting Rp) is attached and supplies VBUS.
class TypeCPortController {
public:
	enum class ConnectedState { None, AsHost, AsDevice };
	enum class Policy { DualRole, SourceOnly, SinkOnly };

	// extra_vbus_sense: another way to see VBUS (e.g. the USB PHY's), which counts too
	using VbusSense = bool (*)();

	TypeCPortController(I2CPeriph &i2c, uint8_t dev_addr, VbusSense extra_vbus_sense = nullptr)
		: i2c{i2c}
		, addr{dev_addr}
		, extra_vbus_sense{extra_vbus_sense} {
	}

	// Print the CC and power status when they change
	void set_debug(bool on) {
		debug = on;
	}

	// Checks it's there, and waits for it to finish its own initialization
	bool init() {
		uint16_t vid = 0, pid = 0;
		if (!read16(Reg::VendorID, vid) || !read16(Reg::ProductID, pid))
			return false;
		vendor_id = vid;
		product_id = pid;

		for (int i = 0; i < 100; i++) {
			uint8_t power_status = 0;
			if (read8(Reg::PowerStatus, power_status) && !(power_status & PowerStatus::Uninitialized))
				break;
			HAL_Delay(1);
		}

		write16(Reg::Alert, 0xFFFF);
		write8(Reg::Command, Command::DisableSourceVbus);
		write8(Reg::Command, Command::EnableVbusDetect);
		return true;
	}

	uint16_t get_vendor_id() const {
		return vendor_id;
	}
	uint16_t get_product_id() const {
		return product_id;
	}

	ConnectedState get_state() const {
		return state;
	}

	// Look for a connection with this policy (drops any connection: call when unattached, or to restart)
	void start(Policy new_policy) {
		policy = new_policy;
		source_vbus(false);
		state = ConnectedState::None;
		attach = Attach::Looking;
		candidate_tm = 0;

		switch (policy) {
			case Policy::DualRole:
				// Toggle between Rp and Rd until something's attached
				write8(Reg::RoleControl, RoleControl::DRP | RoleControl::rp_default() | RoleControl::cc(CC::Rd));
				write8(Reg::Command, Command::Look4Connection);
				break;
			case Policy::SourceOnly:
				write8(Reg::RoleControl, RoleControl::rp_default() | RoleControl::cc(CC::Rp));
				break;
			case Policy::SinkOnly:
				write8(Reg::RoleControl, RoleControl::rp_default() | RoleControl::cc(CC::Rd));
				break;
		}

		// (Again: the PTN5110 can ignore it at power-on, while it's in its dead battery mode)
		write8(Reg::Command, Command::EnableVbusDetect);
	}

	// Call every few ms
	void process() {
		uint8_t cc_status = 0;
		if (!read8(Reg::CCStatus, cc_status))
			return;

		if (debug)
			print_changes(cc_status);

		auto now = HAL_GetTick();
		bool presenting_rd = cc_status & CCStatus::ConnectResult; // only valid when not toggling
		auto cc1 = cc_status & 0b11;
		auto cc2 = (cc_status >> 2) & 0b11;

		switch (attach) {
			case Attach::Looking: {
				if (cc_status & CCStatus::Looking4Connection)
					return;

				// What we see: a sink (Rd) while we present Rp, or a source (Rp: Default, 1.5A, 3A) while we
				// present Rd. (When toggling, ConnectResult says which we ended up presenting.)
				bool as_source = policy == Policy::SourceOnly || (policy == Policy::DualRole && !presenting_rd);
				Attach seen = Attach::Looking;
				if (as_source && (cc1 == SrcRd || cc2 == SrcRd))
					seen = Attach::SourceDebounce;
				else if (!as_source && (cc1 != 0 || cc2 != 0))
					seen = Attach::SinkDebounce;

				if (seen == Attach::Looking) {
					// Toggling stopped without a connection (e.g. a debug accessory, or Ra only): look again
					if (policy == Policy::DualRole)
						write8(Reg::Command, Command::Look4Connection);
					return;
				}

				// Hold the termination we ended up with while we debounce
				write8(Reg::RoleControl,
					   RoleControl::rp_default() | RoleControl::cc(seen == Attach::SourceDebounce ? CC::Rp : CC::Rd));
				attach = seen;
				candidate_tm = now;
			} break;

			case Attach::SourceDebounce:
				if (cc1 != SrcRd && cc2 != SrcRd) {
					restart();
				} else if (now - candidate_tm >= CCDebounceMs) {
					source_vbus(true);
					attach = Attach::Source;
					state = ConnectedState::AsHost;
				}
				break;

			case Attach::SinkDebounce:
				if (cc1 == 0 && cc2 == 0) {
					restart();
				} else if (now - candidate_tm >= CCDebounceMs && vbus_present()) {
					attach = Attach::Sink;
					state = ConnectedState::AsDevice;
				}
				break;

			case Attach::Source:
				// The sink's Rd is gone
				if (cc1 != SrcRd && cc2 != SrcRd) {
					if (now - candidate_tm >= DetachDebounceMs)
						restart();
				} else
					candidate_tm = now;
				break;

			case Attach::Sink:
				// The source took VBUS away
				if (!vbus_present()) {
					if (now - candidate_tm >= DetachDebounceMs)
						restart();
				} else
					candidate_tm = now;
				break;
		}
	}

	bool vbus_present() {
		uint8_t power_status = 0;
		if (read8(Reg::PowerStatus, power_status) && (power_status & PowerStatus::VbusPresent))
			return true;
		return extra_vbus_sense && extra_vbus_sense();
	}

	bool is_sourcing_vbus() {
		uint8_t power_status = 0;
		return read8(Reg::PowerStatus, power_status) && (power_status & PowerStatus::SourcingVbus);
	}

	uint8_t read_cc_status() {
		uint8_t v = 0;
		read8(Reg::CCStatus, v);
		return v;
	}

private:
	void print_changes(uint8_t cc_status) {
		uint8_t power_status = 0;
		read8(Reg::PowerStatus, power_status);
		if (cc_status == printed_cc_status && power_status == printed_power_status)
			return;
		printed_cc_status = cc_status;
		printed_power_status = power_status;
		TCPCI_PRINTF("TCPC: CC_STATUS %02x (%s%s, CC1 %u, CC2 %u), POWER_STATUS %02x (VBUS %s%s)%s\n",
					 cc_status,
					 (cc_status & CCStatus::Looking4Connection) ? "toggling, " : "",
					 (cc_status & CCStatus::ConnectResult) ? "Rd" : "Rp",
					 cc_status & 0b11,
					 (cc_status >> 2) & 0b11,
					 power_status,
					 (power_status & PowerStatus::VbusPresent) ? "present" : "absent",
					 (power_status & PowerStatus::SourcingVbus) ? ", sourcing" : "",
					 (extra_vbus_sense && extra_vbus_sense()) ? " (PHY: VBUS valid)" : "");
	}

	void restart() {
		start(policy);
	}

	void source_vbus(bool on) {
		write8(Reg::Command, on ? Command::SourceVbusDefault : Command::DisableSourceVbus);
	}

	enum class Attach { Looking, SourceDebounce, SinkDebounce, Source, Sink };

	// tCCDebounce (100-200ms), and how long a detach must last
	static constexpr uint32_t CCDebounceMs = 150;
	static constexpr uint32_t DetachDebounceMs = 20;

	struct Reg {
		static constexpr uint8_t VendorID = 0x00;
		static constexpr uint8_t ProductID = 0x02;
		static constexpr uint8_t Alert = 0x10;
		static constexpr uint8_t RoleControl = 0x1A;
		static constexpr uint8_t CCStatus = 0x1D;
		static constexpr uint8_t PowerStatus = 0x1E;
		static constexpr uint8_t Command = 0x23;
	};

	enum class CC : uint8_t { Ra = 0, Rp = 1, Rd = 2, Open = 3 };

	struct RoleControl {
		static constexpr uint8_t DRP = 1u << 6;
		static constexpr uint8_t rp_default() {
			return 0u << 4; // Rp: default USB power
		}
		static constexpr uint8_t cc(CC both) {
			return (uint8_t(both) << 2) | uint8_t(both);
		}
	};

	struct CCStatus {
		static constexpr uint8_t Looking4Connection = 1u << 5;
		static constexpr uint8_t ConnectResult = 1u << 4; // 0: presenting Rp, 1: presenting Rd
	};
	// CC states while we present Rp
	static constexpr uint8_t SrcRd = 2;

	struct PowerStatus {
		static constexpr uint8_t Uninitialized = 1u << 6;
		static constexpr uint8_t SourcingVbus = 1u << 4;
		static constexpr uint8_t VbusPresent = 1u << 2;
	};

	struct Command {
		static constexpr uint8_t EnableVbusDetect = 0x22;
		static constexpr uint8_t DisableSourceVbus = 0x66;
		static constexpr uint8_t SourceVbusDefault = 0x77;
		static constexpr uint8_t Look4Connection = 0x99;
	};

	bool read8(uint8_t reg, uint8_t &val) {
		return i2c.mem_read(addr, reg, 1, &val, 1) == I2CPeriph::I2C_NO_ERR;
	}

	bool read16(uint8_t reg, uint16_t &val) {
		uint8_t b[2]{};
		if (i2c.mem_read(addr, reg, 1, b, 2) != I2CPeriph::I2C_NO_ERR)
			return false;
		val = b[0] | (b[1] << 8);
		return true;
	}

	bool write8(uint8_t reg, uint8_t val) {
		return i2c.mem_write(addr, reg, 1, &val, 1) == I2CPeriph::I2C_NO_ERR;
	}

	bool write16(uint8_t reg, uint16_t val) {
		uint8_t b[2]{uint8_t(val & 0xFF), uint8_t(val >> 8)};
		return i2c.mem_write(addr, reg, 1, b, 2) == I2CPeriph::I2C_NO_ERR;
	}

	I2CPeriph &i2c;
	uint8_t addr; // shifted (8-bit)
	uint16_t vendor_id = 0;
	uint16_t product_id = 0;
	Policy policy = Policy::DualRole;
	Attach attach = Attach::Looking;
	ConnectedState state = ConnectedState::None;
	uint32_t candidate_tm = 0;
	VbusSense extra_vbus_sense = nullptr;
	bool debug = false;
	uint8_t printed_cc_status = 0xFF;
	uint8_t printed_power_status = 0xFF;
};

} // namespace mdrivlib
