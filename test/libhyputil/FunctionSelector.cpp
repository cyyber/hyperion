/*
	This file is part of hyperion.

	hyperion is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	hyperion is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with hyperion.  If not, see <http://www.gnu.org/licenses/>.
*/
/**
 * Unit tests for FunctionSelector.
 */

#include <libhyputil/FunctionSelector.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <sstream>


namespace hyperion::util::test
{

BOOST_AUTO_TEST_SUITE(FunctionSelectorTest)

BOOST_AUTO_TEST_CASE(conversions)
{
	// The selector is the first four bytes of the SHA3-512 hash of the signature.
	BOOST_CHECK_EQUAL(
		util::selectorFromSignatureH32("test()"),
		util::FixedHash<4>(0xa1434898)
	);
	BOOST_CHECK_EQUAL(
		util::selectorFromSignatureU32("test()"),
		0xa1434898
	);
	BOOST_CHECK_EQUAL(
		util::selectorFromSignatureU256("test()"),
		u256("0xa143489800000000000000000000000000000000000000000000000000000000")
	);
}

BOOST_AUTO_TEST_CASE(event_selector)
{
	// The event selector is the whole SHA3-512 hash of the signature, and the function selector
	// of the same signature is its first four bytes.
	BOOST_CHECK_EQUAL(
		util::eventSelectorFromSignature("test()"),
		util::h512(
			"0xa14348981835e4cdfa777e41eaf6ed976ed73c7cf790852131ae989448a285cd"
			"a38e8a6113b152ef7b9c6004087fcd1c3a497f958011c0705d5e39c2fbd9d7ab"
		)
	);
	BOOST_CHECK_EQUAL(
		util::FixedHash<4>(util::eventSelectorFromSignature("test()"), util::FixedHash<4>::AlignLeft),
		util::selectorFromSignatureH32("test()")
	);
}

BOOST_AUTO_TEST_CASE(reserved_error_selectors)
{
	BOOST_CHECK(util::isReservedErrorSelector(0));
	BOOST_CHECK(util::isReservedErrorSelector(0xffffffffu));
	BOOST_CHECK(!util::isReservedErrorSelector(1));
	BOOST_CHECK(!util::isReservedErrorSelector(0xfffffffeu));
}

BOOST_AUTO_TEST_SUITE_END()

}
