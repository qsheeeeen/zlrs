/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <zephyr/ztest.h>

/* Zephyr's array initializer omits the optional per-case name callback. */
template <auto &Values, auto &Names> constexpr ztest_param_values named_cases()
{
	static_assert(ARRAY_SIZE(Values) == ARRAY_SIZE(Names));
	return {.values = Values,
		.count = ARRAY_SIZE(Values),
		.elem_size = sizeof(Values[0]),
		.name_cb = [](size_t index, const void *) { return Names[index]; }};
}
