/* Part of the loader (included by loader.c, not compiled alone): the battery, read through the firmware's charger protocols. */
static void print(const char *fmt, ...);
static void flush_log(void);
static void put_char(char c);

/*
 * Open-circuit voltage + 80 mOhm IR-compensated SOC estimate (matching drivers/board/battery_core.h).
 * Firmware current_ma is positive while discharging and negative while charging; values outside
 * [-20000, 20000] mA are ignored as bogus readings.
 */
static int
soc_from_voltage(uint32_t mv, int32_t current_ma)
{
	static const struct {
		int mv, tenths;
	} table[] = {
		{ 3400, 0 }, { 3500, 20 }, { 3600, 50 }, { 3680, 100 }, { 3730, 150 },
		{ 3760, 200 }, { 3790, 300 }, { 3830, 400 }, { 3880, 500 }, { 3940, 600 },
		{ 4010, 700 }, { 4090, 800 }, { 4180, 900 }, { 4280, 950 }, { 4380, 1000 },
	};
	const int n = (int)(sizeof(table) / sizeof(table[0]));
	int ma = (current_ma >= -20000 && current_ma <= 20000) ? (int)current_ma : 0;
	int ocv_mv = (int)mv + ma * 80 / 1000;
	int tenths = 1000;

	if (ocv_mv <= table[0].mv) {
		return 0;
	}
	for (int i = 1; i < n; i++) {
		if (ocv_mv < table[i].mv) {
			int dm = table[i].mv - table[i - 1].mv;
			int dt = table[i].tenths - table[i - 1].tenths;
			tenths = table[i - 1].tenths + (ocv_mv - table[i - 1].mv) * dt / dm;
			break;
		}
	}
	return (tenths + 5) / 10;
}

/* Read-only status query.  No TakeAction call and no charger-limit writes are made here. */
static void
charger_poll(void)
{
	struct qcom_battery_status status;
	uint32_t action = 0xffffffffu, flags = 0, voltage = 0;
	uint8_t present = 0, plugged = 0;
	efi_status s;
	efi_status presence_status = (efi_status)-1, charger_status = (efi_status)-1;
	efi_status voltage_status = (efi_status)-1, gauge_status = (efi_status)-1;
	int have_soc = 0, have_voltage = 0;

	if (!charger_enabled) {
		return;
	}
	memset(&status, 0, sizeof(status));

	charger_shared.sequence++;
	__asm__ volatile ("dmb ish" ::: "memory");
	if (CHARGER_EX != NULL) {
		presence_status = CHARGER_EX->get_battery_presence(&present);
		s = presence_status;
		if (!EFI_ERROR(s) && present) flags |= LOADER_BATTERY_PRESENT;
		charger_status = CHARGER_EX->get_charger_presence(&plugged);
		s = charger_status;
		if (!EFI_ERROR(s) && plugged) flags |= LOADER_BATTERY_CHARGER_PRESENT;
		voltage_status = CHARGER_EX->get_battery_voltage(&voltage);
		s = voltage_status;
		if (!EFI_ERROR(s) && voltage >= 2500 && voltage <= 5000) {
			have_voltage = 1;
			flags |= LOADER_BATTERY_VOLTAGE_VALID;
			charger_shared.voltage_mv = (int32_t)voltage;
		}
	}
	if (QCOM_CHARGER != NULL) {
		gauge_status = QCOM_CHARGER->get_charging_action(&action, &status, 0);
		s = gauge_status;
		if (!EFI_ERROR(s)) {
			charger_shared.charger_action = action;
			if (status.battery_voltage_mv >= 2500 && status.battery_voltage_mv <= 5000) {
				charger_shared.voltage_mv = status.battery_voltage_mv;
				have_voltage = 1;
				flags |= LOADER_BATTERY_VOLTAGE_VALID;
			}
			charger_shared.current_ma = status.charge_current_ma;
			charger_shared.temperature_c = status.battery_temperature_c;
			/*
			 * GetChargingAction returns the firmware's state of charge in word [2] of its
			 * output (confirmed by dumping the raw buffer on this device). Trust it only
			 * when it agrees within 15 percentage points of the OCV+IR-compensated cell
			 * estimate (otherwise e.g. a stubbed 15% reading on a 4.39 V battery falls
			 * back to the voltage estimate).
			 */
			if (status.state_of_charge >= 0 && status.state_of_charge <= 100) {
				int vmv = have_voltage ? charger_shared.voltage_mv : 0;
				if (have_voltage) {
					int est = soc_from_voltage((uint32_t)vmv, charger_shared.current_ma);
					int diff = status.state_of_charge - est;
					if (diff >= -15 && diff <= 15) {
						charger_shared.soc_percent = status.state_of_charge;
						have_soc = 1;
						flags |= LOADER_BATTERY_VALID;
					}
				} else {
					charger_shared.soc_percent = status.state_of_charge;
					have_soc = 1;
					flags |= LOADER_BATTERY_VALID;
				}
			}
		}
	}
	if (!have_soc && have_voltage) {
		charger_shared.soc_percent = soc_from_voltage((uint32_t)charger_shared.voltage_mv, charger_shared.current_ma);
		flags |= LOADER_BATTERY_VALID | LOADER_BATTERY_SOC_ESTIMATED;
	}
	if (plugged && charger_shared.soc_percent < 100) {
		flags |= LOADER_BATTERY_CHARGING;
	}
	charger_shared.flags = flags;
	charger_shared.polls++;
	if (!(flags & LOADER_BATTERY_VALID)) charger_shared.failures++;
	if (charger_shared.polls == 1 || !(flags & LOADER_BATTERY_VALID)) {
		print("battery: query status presence=%x charger=%x voltage=%x gauge=%x; present=%d plugged=%d action=%x\n",
		    (uint64_t)presence_status, (uint64_t)charger_status, (uint64_t)voltage_status,
		    (uint64_t)gauge_status, (uint64_t)present, (uint64_t)plugged, (uint64_t)action);
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	charger_shared.sequence++;
	clean_dcache((uint64_t)(uintptr_t)&charger_shared,
	    (uint64_t)(uintptr_t)&charger_shared + sizeof(charger_shared));
}
