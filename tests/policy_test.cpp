#include "boot_plan.h"
#include "drivers.h"
#include "error.h"
#include "ibft.h"
#include "network.h"
#include "registry.h"
#include "storage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <print>
#include <stdexcept>

using namespace nic_onboard;

namespace {
	void check(bool condition, const char* expression)
	{
		if (!condition)
			throw std::runtime_error{ expression };
	}
#define CHECK(expression) ::check(static_cast<bool>(expression), #expression)

	// the action has to throw an Error whose message starts like this
	template<typename Action>
	void expect_error(const std::wstring_view& message, Action action)
	{
		auto failed = false;
		try {
			action();
		}
		catch (const Error& e) {
			failed = e.message().starts_with(message);
		}

		CHECK(failed);
	}

	NetworkAdapter adapter(std::wstring instance = L"PCI\\VEN_8086\\SLOT_1", std::wstring mac = L"001122334455")
	{
		return { std::move(instance), L"Test Ethernet", L"TestNic", L"{network-class}\\0003", L"{running-guid}", std::move(mac), true, L"X:\\Driver\\test.inf" };
	}

	RegistrySnapshot snapshot()
	{
		return { 2, { { 0, L"{original-guid}", L"PCI\\ORIGINAL", true } }, {}, {}, L"System32\\drivers\\test.sys", 4 };
	}

	const auto package = DriverPackage{ L"oem9.inf", L"W:\\DriverStore\\test" };

	void windows_selection()
	{
		// not the local one, and not WinPE's own X:
		CHECK(choose_windows({ { L"C:\\", false }, { L"x:\\", true }, { L"W:\\", true } }).root == L"W:\\");
		::expect_error(L"Multiple", [] { choose_windows({ { L"W:\\", true }, { L"V:\\", true } }); });
		::expect_error(L"No Windows installation was found on the iSCSI disk", [] { choose_windows({ { L"C:\\", false } }); });
		::expect_error(L"No Windows installation", [] { choose_windows({ { L"X:\\", true }, { L"C:\\", false } }); });
		::expect_error(L"No Windows installation", [] { choose_windows({}); });
	}

	void adapter_selection()
	{
		// without an iBFT the connected physical adapter has to be the only one
		auto first = ::adapter();
		auto second = ::adapter(L"PCI\\VEN_8086\\SLOT_2", L"AABBCCDDEEFF");
		::expect_error(L"Multiple", [&] { choose_adapter({ first, second }, std::nullopt); });
		CHECK(choose_adapter({ ::adapter(L"pci\\ven_8086\\slot_1") }, std::nullopt).instance.ends_with(L"slot_1"));

		auto disconnected = ::adapter();
		disconnected.connected = false;
		CHECK(choose_adapter({ disconnected, second, ::adapter(L"ROOT\\VIRTUAL") }, std::nullopt).instance.ends_with(L"SLOT_2"));
		::expect_error(L"No matching", [&] { choose_adapter({ disconnected }, std::nullopt); });

		auto withoutDriver = ::adapter();
		withoutDriver.inf.clear();
		::expect_error(L"No matching", [&] { choose_adapter({ withoutDriver }, std::nullopt); });

		// a working driver also means a service and a class instance
		auto withoutService = ::adapter();
		withoutService.service.clear();
		auto withoutClass = ::adapter();
		withoutClass.class_key.clear();
		::expect_error(L"No matching", [&] { choose_adapter({ withoutService, withoutClass }, std::nullopt); });
		::expect_error(L"The network adapter this machine booted from", [&] { choose_adapter({ withoutService }, L"001122334455"); });

		// VMBUS (Hyper-V) and USB adapters are physical, software adapters are not - not even with the boot MAC
		CHECK(choose_adapter({ ::adapter(L"VMBUS\\{f8615163}") }, std::nullopt).instance.starts_with(L"VMBUS"));
		CHECK(choose_adapter({ ::adapter(L"usb\\vid_0b95&pid_1790") }, std::nullopt).instance.starts_with(L"usb"));
		::expect_error(L"No matching", [&] { choose_adapter({ ::adapter(L"SWD\\MSRRAS"), ::adapter(L"ROOT\\NET\\0000") }, std::nullopt); });
		::expect_error(L"The network adapter this machine booted from", [&] { choose_adapter({ ::adapter(L"ROOT\\NET\\0000") }, L"001122334455"); });
		::expect_error(L"No matching", [&] { choose_adapter({}, std::nullopt); });

		// the iBFT names the boot adapter among several, whatever the case of its MAC
		CHECK(choose_adapter({ first, second }, L"aabbccddeeff").instance.ends_with(L"SLOT_2"));
		CHECK(choose_adapter({ first, second }, L"001122334455").instance.ends_with(L"SLOT_1"));
		CHECK(choose_adapter({ second, first }, L"001122334455").instance.ends_with(L"SLOT_1"));

		// a duplicate MAC cannot be resolved by enumeration order; a disconnected duplicate is not a candidate
		auto duplicate = ::adapter(L"PCI\\VEN_8086\\SLOT_3", L"aabbccddeeff");
		::expect_error(L"Multiple connected network adapters match", [&] { choose_adapter({ second, duplicate }, L"AABBCCDDEEFF"); });
		::expect_error(L"Multiple connected network adapters match", [&] { choose_adapter({ duplicate, second }, L"AABBCCDDEEFF"); });
		duplicate.connected = false;
		CHECK(choose_adapter({ duplicate, second }, L"AABBCCDDEEFF").instance.ends_with(L"SLOT_2"));

		// and it is binding: a boot adapter WinPE cannot use is not replaced by another one
		::expect_error(L"The network adapter this machine booted from (AA:BB:CC:DD:EE:FF)", [&] { choose_adapter({ first }, L"AABBCCDDEEFF"); });
		::expect_error(L"The network adapter this machine booted from", [&] { choose_adapter({ disconnected, second }, L"001122334455"); });
	}

	void boot_plan()
	{
		// a new adapter: the next free slot, the GUID of the original adapter, loaded at boot
		auto observed = ::snapshot();
		auto plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.control_set == 2 && plan.class_slot == 1);
		CHECK(plan.network_guid == L"{original-guid}" && plan.published_inf == L"oem9.inf");
		CHECK(plan.device_instance == L"PCI\\VEN_8086\\SLOT_1" && plan.service == L"TestNic");
		CHECK(plan.boot_flags == 5 && plan.service_start == 0);

		// onboarded before: the slot is used again
		observed.classes.push_back({ 7, L"{ORIGINAL-GUID}", L"PCI\\ONBOARDED", true });
		observed.existing_device_slot = 7;
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.class_slot == 7);

		// two different bound adapters, and nothing tells which one is the original
		observed.existing_device_slot.reset();
		observed.classes.push_back({ 3, L"{other-guid}", L"PCI\\OTHER", true });
		::expect_error(L"The original boot adapter", [&] { BootPlan::Create(observed, ::adapter(), ::package); });

		// unless this machine's adapter already is one of them
		observed.existing_device_slot = 3;
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.network_guid == L"{other-guid}" && plan.class_slot == 3);

		for (auto& entry : observed.classes)
			entry.tcpip_bound = false;
		::expect_error(L"The original boot adapter", [&] { BootPlan::Create(observed, ::adapter(), ::package); });

		for (auto invalid : { 0u, 1000u }) {
			observed.boot_control_set = invalid;
			::expect_error(L"The network-boot Windows has an invalid boot control set", [&] { BootPlan::Create(observed, ::adapter(), ::package); });
		}

		// 999 is the last valid control set, and a package without a published INF is not staged
		observed = ::snapshot();
		observed.boot_control_set = 999;
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).control_set == 999);
		::expect_error(L"The network-boot Windows has an invalid boot control set", [&] { BootPlan::Create(::snapshot(), ::adapter(), DriverPackage{}); });
	}

	void boot_plan_details()
	{
		// the first free slot, wherever the gap is
		auto observed = ::snapshot();
		observed.classes.push_back({ 1, {}, L"ROOT\\NDISWAN", false });
		observed.classes.push_back({ 3, {}, L"SWD\\MSRRAS", false });
		auto plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.class_slot == 2);

		// software adapters bound to TCP/IP, and entries without a GUID, are never the original boot adapter
		observed = ::snapshot();
		observed.classes.push_back({ 1, L"{vpn-guid}", L"ROOT\\VPN", true });
		observed.classes.push_back({ 2, L"{wan-guid}", L"swd\\wan", true });
		observed.classes.push_back({ 4, L"", L"PCI\\NOGUID", true });
		observed.classes.push_back({ 5, L"{vmbus-guid}", L"VMBUS\\NIC", false });
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.network_guid == L"{original-guid}" && plan.class_slot == 3);

		// adapters onboarded earlier share the original GUID: that is still one original, whatever the case
		observed = ::snapshot();
		observed.classes.push_back({ 1, L"{ORIGINAL-guid}", L"PCI\\EARLIER", true });
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.network_guid == L"{original-guid}" && plan.class_slot == 2);

		// a VMBUS or USB adapter can be the original as well
		observed = ::snapshot();
		observed.classes.front().hardware_id = L"VMBUS\\{f8615163-df3e-46c5-913f-f2d2f965ed0e}";
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).network_guid == L"{original-guid}");
		observed.classes.front().hardware_id = L"USB\\VID_0B95&PID_1790";
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).network_guid == L"{original-guid}");

		// onboarded before, but that slot lost its binding: keep the slot, take the one original GUID
		observed = ::snapshot();
		observed.classes.push_back({ 6, L"{stale-guid}", L"PCI\\ONBOARDED", false });
		observed.existing_device_slot = 6;
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.class_slot == 6 && plan.network_guid == L"{original-guid}");

		// the device points to a slot that does not exist (any more): it is a new adapter
		observed = ::snapshot();
		observed.existing_device_slot = 42;
		plan = BootPlan::Create(observed, ::adapter(), ::package);
		CHECK(plan.class_slot == 1);

		// the service keeps the boot flags it has in WinPE and is loaded for the network boot
		observed = ::snapshot();
		observed.live_boot_flags = 0;
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).boot_flags == 1);
		observed.live_boot_flags = 1;
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).boot_flags == 1);

		// the binary's path is decided later, when it is in place
		CHECK(plan.image_path.empty());

		// 0000 to 9999 are all taken
		observed = ::snapshot();
		for (auto slot = std::uint32_t{ 1 }; slot <= 9999; slot++)
			observed.classes.push_back({ slot, {}, L"ROOT\\FILLER", false });
		::expect_error(L"The network-boot Windows has no free network class instance slot", [&] { BootPlan::Create(observed, ::adapter(), ::package); });

		// unless this adapter already has one of them
		observed.existing_device_slot = 9999;
		CHECK(BootPlan::Create(observed, ::adapter(), ::package).class_slot == 9999);
	}

	// an iBFT as iPXE writes it: ACPI header, control block with the fixed four offsets, then the NIC blocks
	struct Ibft
	{
		std::vector<std::byte> bytes = std::vector<std::byte>(48 + 18);

		Ibft()
		{
			// control block: id 1, length 18 (header, extensions, initiator, nic0, tgt0, nic1, tgt1)
			Put(48, std::uint8_t{ 1 });
			Put(50, std::uint16_t{ 18 });
		}

		template<typename T>
		void Put(std::size_t offset, const T& value)
		{
			if (offset + sizeof(value) > bytes.size())
				bytes.resize(offset + sizeof(value));

			std::memcpy(bytes.data() + offset, &value, sizeof(value));
		}

		// appends a NIC block with these flags and MAC, linked from control slot 0 (nic0) or 1 (nic1)
		void AddNic(std::size_t slot, std::uint8_t flags, const std::array<std::uint8_t, 6>& mac)
		{
			auto offset = static_cast<std::uint16_t>(bytes.size());
			bytes.resize(offset + 102);
			Put(offset, std::uint8_t{ 3 });
			Put(offset + 2, std::uint16_t{ 102 });
			Put(offset + 5, flags);
			Put(offset + 90, mac);
			Put(56 + 4 * slot + 2, offset);
		}
	};

	void ibft_parsing()
	{
		constexpr auto first = std::array<std::uint8_t, 6>{ 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
		constexpr auto second = std::array<std::uint8_t, 6>{ 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };

		// two NICs, the second one booted
		auto table = Ibft{};
		table.AddNic(0, 1, first);
		table.AddNic(1, 1 | 2, second);
		CHECK(boot_mac_from_ibft(table.bytes) == L"AABBCCDDEEFF");

		// a single valid NIC without the boot flag counts, an invalid block does not
		table = Ibft{};
		table.AddNic(0, 0, first);
		table.AddNic(1, 1, second);
		CHECK(boot_mac_from_ibft(table.bytes) == L"AABBCCDDEEFF");

		// neither two selected NICs nor two unselected NICs may fall back to normal adapter selection
		for (auto flags : { 1u, 3u }) {
			for (auto reverse : { false, true }) {
				table = Ibft{};
				table.AddNic(0, static_cast<std::uint8_t>(flags), reverse ? second : first);
				table.AddNic(1, static_cast<std::uint8_t>(flags), reverse ? first : second);
				::expect_error(L"The iSCSI boot firmware table", [&] { boot_mac_from_ibft(table.bytes); });
			}

			// repeated blocks naming the same NIC are not ambiguous
			table = Ibft{};
			table.AddNic(0, static_cast<std::uint8_t>(flags), first);
			table.AddNic(1, static_cast<std::uint8_t>(flags), first);
			CHECK(boot_mac_from_ibft(table.bytes) == L"001122334455");
		}

		// a single selected NIC still wins when it appears first
		table = Ibft{};
		table.AddNic(0, 1 | 2, first);
		table.AddNic(1, 1, second);
		CHECK(boot_mac_from_ibft(table.bytes) == L"001122334455");

		// no NIC at all, and a table too short to hold a control block
		CHECK(!boot_mac_from_ibft(Ibft{}.bytes));
		::expect_error(L"The iSCSI boot firmware table", [] { boot_mac_from_ibft(std::vector<std::byte>(40)); });

		// something else where the control block should be
		table = Ibft{};
		table.Put(48, std::uint8_t{ 2 });
		::expect_error(L"The iSCSI boot firmware table is damaged", [&] { boot_mac_from_ibft(table.bytes); });

		// blocks that are not usable NICs are skipped: an all-zero MAC, another block type, a block cut off by the table end
		table = Ibft{};
		table.AddNic(0, 1 | 2, {});
		table.AddNic(1, 1, second);
		CHECK(boot_mac_from_ibft(table.bytes) == L"AABBCCDDEEFF");

		table = Ibft{};
		table.AddNic(0, 1 | 2, first);
		table.Put(table.bytes.size() - 102, std::uint8_t{ 4 });
		CHECK(!boot_mac_from_ibft(table.bytes));

		table = Ibft{};
		table.AddNic(0, 1, first);
		table.AddNic(1, 1 | 2, second);
		table.bytes.resize(table.bytes.size() - 1);
		CHECK(boot_mac_from_ibft(table.bytes) == L"001122334455");
	}

	void verification()
	{
		const auto valid = VerificationReport{ true, true, true, true, true, true };
		CHECK(valid.passed());

		for (auto field : { &VerificationReport::control_set, &VerificationReport::device, &VerificationReport::adapter_class, &VerificationReport::service, &VerificationReport::tcpip_binding, &VerificationReport::binary }) {
			auto invalid = valid;
			invalid.*field = false;
			CHECK(!invalid.passed());
		}
	}
}

int main()
{
	try {
		::windows_selection();
		::adapter_selection();
		::boot_plan();
		::boot_plan_details();
		::ibft_parsing();
		::verification();
		std::println("windows, adapter and boot plan tests passed");
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "[failed] {}", e.what());
		return 1;
	}

	return 0;
}
