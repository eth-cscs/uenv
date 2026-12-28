// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

namespace test {

// The factor given with --stress-scale on the command line of the unit tests,
// 1 if it was not given.
//
// A stress test repeats something many times to catch a problem that only
// happens now and then, such as a race. Multiply its number of repetitions by
// this factor, and give it the tag "[.stress]" and no other tag:
//
//     TEST_CASE("barrier many rounds: stress", "[.stress]") {
//         const unsigned rounds = 1000 * test::stress_scale();
//
// The leading dot hides the test, but Catch2 runs a hidden test whenever a
// filter on the command line matches it. With a second tag such as
// "[proc_barrier]", `./test/unit "[proc_barrier]"` would run it. Start its
// name with the module instead, so that one module's stress tests can be
// selected by name: `./test/unit "[stress]barrier*"`.
//
// Run every stress test with `./test/unit "[stress]"`, and with more
// repetitions with `./test/unit "[stress]" --stress-scale 100`.
unsigned stress_scale();

} // namespace test
