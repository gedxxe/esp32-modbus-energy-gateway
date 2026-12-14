// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Minimal stand-in for the Unity assertions used by the upstream Adaptive-LoRa
// host fixtures (test/support/*.h). Any failure prints and aborts the run, so a
// failed fixture assertion can never be mistaken for a pass.
#include <cstdio>
#include <cstdlib>

#define UNITY_SHIM_FAIL(msg) do { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg); std::exit(2); } while (0)
#define TEST_FAIL_MESSAGE(m) UNITY_SHIM_FAIL(m)
#define TEST_ASSERT_TRUE(x) do { if (!(x)) UNITY_SHIM_FAIL(#x); } while (0)
#define TEST_ASSERT_TRUE_MESSAGE(x, m) do { if (!(x)) UNITY_SHIM_FAIL(m); } while (0)
#define TEST_ASSERT_FALSE_MESSAGE(x, m) do { if (x) UNITY_SHIM_FAIL(m); } while (0)
#define TEST_ASSERT_NULL(x) do { const void *unity_p = (x); if (unity_p) { std::printf("non-null: %s\n", static_cast<const char *>(unity_p)); UNITY_SHIM_FAIL(#x); } } while (0)
#define TEST_ASSERT_NULL_MESSAGE(x, m) do { if ((x) != nullptr) UNITY_SHIM_FAIL(m); } while (0)
#define TEST_ASSERT_EQUAL_INT(e, a) do { if ((long long)(e) != (long long)(a)) UNITY_SHIM_FAIL(#a); } while (0)
#define TEST_ASSERT_EQUAL_UINT(e, a) TEST_ASSERT_EQUAL_INT(e, a)
#define TEST_ASSERT_EQUAL_UINT_MESSAGE(e, a, m) do { if ((unsigned long long)(e) != (unsigned long long)(a)) UNITY_SHIM_FAIL(m); } while (0)
#define TEST_ASSERT_EQUAL_UINT8_MESSAGE(e, a, m) TEST_ASSERT_EQUAL_UINT_MESSAGE(e, a, m)
#define TEST_ASSERT_EQUAL_UINT16_MESSAGE(e, a, m) TEST_ASSERT_EQUAL_UINT_MESSAGE(e, a, m)
#define TEST_ASSERT_EQUAL_HEX8_MESSAGE(e, a, m) TEST_ASSERT_EQUAL_UINT_MESSAGE(e, a, m)
