// Replacement for xenia/base/assert.h (only what the vendored GPU headers use). GPL v3, see ../../../../../LICENSE.
#pragma once
#include <cstdio>
#include <cassert>
#include <cstdlib>
#define static_assert_size(type, size) static_assert(sizeof(type) == (size), "unexpected size of " #type)
#define assert_true(cond) ((void)0)
#define assert_false(cond) ((void)0)
#define assert_zero(v) ((void)0)
#define assert_not_zero(v) ((void)0)
#define assert_always(...) ((void)0)
#define assert_not_null(v) ((void)0)
#define assert_unhandled_case(v) ((void)0)
