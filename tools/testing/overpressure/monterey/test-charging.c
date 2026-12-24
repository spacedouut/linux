// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../../drivers/power/supply/monterey_charge.h"

static unsigned int checks;

#define CHECK(condition) do { \
	checks++; \
	if (!(condition)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
			#condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static void expect_limits(int profile, int cycles, int temp_decic,
			  int voltage_uv, int fcc_ua, int fv_uv)
{
	struct monterey_charge_state state = { 0 };
	struct monterey_limits limits = { 0 };
	int rc;

	rc = monterey_charge_limits(&state, profile, cycles, temp_decic,
				    voltage_uv, &limits);
	CHECK(rc == 0);
	CHECK(limits.fcc_ua == fcc_ua);
	CHECK(limits.fv_uv == fv_uv);
}

static void test_charge_tables(void)
{
	/* Profile 0 keeps 1.9 A through the voltage range. */
	expect_limits(0, 0, 200, 4000000, 1900000, 4300000);
	expect_limits(0, 501, 200, 4000000, 1900000, 4200000);

	/* Profile 1 applies cycle-specific step current above 4.061 V. */
	expect_limits(1, 300, 200, 4060000, 1900000, 4300000);
	expect_limits(1, 0, 200, 4061000, 1000000, 4300000);
	expect_limits(1, 301, 200, 4061000, 800000, 4250000);
	expect_limits(1, 500, 200, 4061000, 800000, 4250000);
	expect_limits(1, 501, 200, 4061000, 600000, 4200000);
	expect_limits(1, MONTEREY_CHARGE_CYCLE_MAX, 200, 4061000,
		      600000, 4200000);
	expect_limits(1, -1, 200, 4061000, 600000, 4200000);

	/* JEITA FCC boundaries use deci-degrees C. */
	expect_limits(0, 0, 120, 4000000, 800000, 4300000);
	expect_limits(0, 0, 121, 4000000, 1000000, 4300000);
	expect_limits(0, 0, 150, 4000000, 1000000, 4300000);
	expect_limits(0, 0, 151, 4000000, 1900000, 4300000);

	/* Profile-specific JEITA float-voltage boundaries. */
	expect_limits(0, 0, 430, 4000000, 1900000, 4300000);
	expect_limits(0, 0, 431, 4000000, 1900000, 4060000);
	expect_limits(1, 0, 350, 4000000, 1900000, 4300000);
	expect_limits(1, 0, 351, 4000000, 1900000, 4060000);
}

static void test_hysteresis_safety(void)
{
	struct monterey_charge_state state = { 0 };
	struct monterey_limits limits;
	int rc;

	/* A rising voltage immediately applies the lower FCC safety cap. */
	rc = monterey_charge_limits(&state, 1, 501, 200, 4060000, &limits);
	CHECK(rc == 0 && limits.fcc_ua == 1900000);
	rc = monterey_charge_limits(&state, 1, 501, 200, 4061000, &limits);
	CHECK(rc == 0 && limits.fcc_ua == 600000);

	/* Falling voltage may retain the lower (more restrictive) old FCC. */
	rc = monterey_charge_limits(&state, 1, 501, 200, 4060000, &limits);
	CHECK(rc == 0 && limits.fcc_ua == 600000);

	/* JEITA warm-up immediately lowers FV; cool-down keeps that safe cap. */
	memset(&state, 0, sizeof(state));
	rc = monterey_charge_limits(&state, 1, 0, 350, 4000000, &limits);
	CHECK(rc == 0 && limits.fv_uv == 4300000);
	rc = monterey_charge_limits(&state, 1, 0, 351, 4000000, &limits);
	CHECK(rc == 0 && limits.fv_uv == 4060000);
	rc = monterey_charge_limits(&state, 1, 0, 350, 4000000, &limits);
	CHECK(rc == 0 && limits.fv_uv == 4060000);
}

static void test_fail_closed(void)
{
	struct monterey_charge_state state = { 0 };
	struct monterey_charge_state saved_state;
	struct monterey_limits limits = { 123, 456 };
	struct monterey_limits saved_limits = limits;

	CHECK(monterey_charge_limits(&state, 2, 0, 200, 4000000,
				     &limits) == -EINVAL);
	CHECK(monterey_charge_limits(&state, -1, 0, 200, 4000000,
				     &limits) == -EINVAL);
	CHECK(monterey_charge_limits(&state, 0, -2, 200, 4000000,
				     &limits) == -EINVAL);
	CHECK(monterey_charge_limits(&state, 0, MONTEREY_CHARGE_CYCLE_MAX + 1,
				     200, 4000000, &limits) == -EINVAL);
	CHECK(monterey_charge_limits(&state, 0, 0, 10, 4000000,
				     &limits) == -ERANGE);
	CHECK(monterey_charge_limits(&state, 0, 0, 500, 4000000,
				     &limits) == -ERANGE);
	CHECK(monterey_charge_limits(&state, 0, 0, 200, 3599999,
				     &limits) == -ENODATA);
	CHECK(monterey_charge_limits(&state, 0, 0, 200, 4300001,
				     &limits) == -ENODATA);
	CHECK(monterey_charge_limits(&state, 1, 0, 200, 4060500,
				     &limits) == -ENODATA);
	CHECK(monterey_charge_limits(NULL, 0, 0, 200, 4000000,
				     &limits) == -EINVAL);
	CHECK(monterey_charge_limits(&state, 0, 0, 200, 4000000,
				     NULL) == -EINVAL);

	/* Failed evaluations leave caller state and output untouched. */
	saved_state = state;
	CHECK(monterey_charge_limits(&state, 1, 0, 200, 4060500,
				     &limits) == -ENODATA);
	CHECK(memcmp(&state, &saved_state, sizeof(state)) == 0);
	CHECK(limits.fcc_ua == saved_limits.fcc_ua);
	CHECK(limits.fv_uv == saved_limits.fv_uv);
}

static void test_fg_resistance_selection(void)
{
	CHECK(monterey_fg_profile_from_resistance_ohms(10000) == 0);
	CHECK(monterey_fg_profile_from_resistance_ohms(9000) == 0);
	CHECK(monterey_fg_profile_from_resistance_ohms(11000) == 0);
	CHECK(monterey_fg_profile_from_resistance_ohms(12000) == -ENODATA);

	CHECK(monterey_fg_profile_from_resistance_ohms(13000) == 1);
	CHECK(monterey_fg_profile_from_resistance_ohms(17000) == 1);
	CHECK(monterey_fg_profile_from_resistance_ohms(18000) == 2);
	CHECK(monterey_fg_profile_from_resistance_ohms(21000) == 2);
	CHECK(monterey_fg_profile_from_resistance_ohms(22000) == -ENODATA);

	CHECK(monterey_fg_profile_from_resistance_ohms(26000) == 3);
	CHECK(monterey_fg_profile_from_resistance_ohms(34000) == 3);
	CHECK(monterey_fg_profile_from_resistance_ohms(75000) == -ENODATA);
	CHECK(monterey_fg_profile_from_resistance_ohms(85000) == -ENODATA);
	CHECK(monterey_fg_profile_from_resistance_ohms(86999) == -ENODATA);
	CHECK(monterey_fg_profile_from_resistance_ohms(87000) == 4);
	CHECK(monterey_fg_profile_from_resistance_ohms(98632) == 4);
	CHECK(monterey_fg_profile_from_resistance_ohms(115999) == 4);
	CHECK(monterey_fg_profile_from_resistance_ohms(116000) == -ENODATA);
	CHECK(monterey_fg_profile_from_resistance_ohms(-1) == -EINVAL);
}

int main(void)
{
	CHECK(monterey_thermal_limit(-1, 1900000) == 0);
	CHECK(monterey_thermal_limit(0, 1900000) == 1900000);
	CHECK(monterey_thermal_limit(1, 1900000) == 1900000);
	CHECK(monterey_thermal_limit(2, 1900000) == 1500000);
	CHECK(monterey_thermal_limit(2, 600000) == 600000);
	CHECK(monterey_thermal_limit(3, 600000) == 500000);
	CHECK(monterey_thermal_limit(4, 1900000) == 0);
	CHECK(monterey_thermal_limit(5, 1900000) == 0);
	test_charge_tables();
	test_hysteresis_safety();
	test_fail_closed();
	test_fg_resistance_selection();
	printf("PASS: %u policy checks\n", checks);
	return EXIT_SUCCESS;
}
