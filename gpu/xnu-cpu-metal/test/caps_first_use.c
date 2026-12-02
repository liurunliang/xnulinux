// SPDX-License-Identifier: GPL-2.0-or-later
// An image whose initializer is the first use of the Metal device (test_caps_open.mm loads it with dlopen).
extern void xcm_test_first_use(void);

__attribute__((constructor)) static void first_use(void) {
    xcm_test_first_use();
}
