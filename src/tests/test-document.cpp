//
// @author hxAri (hxari)
// @create 2026-11-22 00:00
// @update -
// @github https://github.com/uranite-lang/uranite-lsp
//
// Uranite Copyright (c) 2025 - hxAri <hxari@proton.me>
// Uranite Licence under GNU General Public Licence v3
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// any later version.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.
//

#include <gtest/gtest.h>

#include "uranite-lsp/text/document.hpp"
#include "uranite-lsp/text/position.hpp"

using namespace uranite::lsp::text;

TEST( DocumentTest, FullTextUpdate ) {
	Document doc( "file:///t.urn", "hello", 1 );
	EXPECT_EQ( doc.text(), "hello" );
	doc.update( "world", 2 );
	EXPECT_EQ( doc.text(), "world" );
	EXPECT_EQ( doc.version(), 2 );
}

TEST( DocumentTest, Lines ) {
	Document doc( "file:///t.urn", "a\nb\nc", 1 );
	testing::internal::Strings ls = doc.lines();
	ASSERT_EQ( ls.size(), 3u );
	EXPECT_EQ( ls[ 0 ], "a" );
	EXPECT_EQ( ls[ 1 ], "b" );
	EXPECT_EQ( ls[ 2 ], "c" );
}

TEST( Utf16Conversion, AsciiRoundTrip ) {
	std::string line = "hello";
	EXPECT_EQ( utf16ToByteOffset( line, 2 ), 2u );
	EXPECT_EQ( byteOffsetToUtf16( line, 2 ), 2u );
}

TEST( Utf16Conversion, MultiByte ) {
	std::string line;
	line.push_back( 'a' );
	line.push_back( static_cast<char>( 0xC3 ) );
	line.push_back( static_cast<char>( 0xA9 ) );
	line.push_back( 'b' );
	// UTF-16: a(1) é(1) b(1) = 3 chars; byte offsets: a=1, é=3, b=4
	EXPECT_EQ( utf16ToByteOffset( line, 0 ), 0u );
	EXPECT_EQ( utf16ToByteOffset( line, 1 ), 1u );
	EXPECT_EQ( utf16ToByteOffset( line, 2 ), 3u );
	EXPECT_EQ( utf16ToByteOffset( line, 3 ), 4u );
	EXPECT_EQ( byteOffsetToUtf16( line, 3 ), 2u );
}

TEST( DocumentTest, IncrementalEdit ) {
	Document doc( "file:///t.urn", "hello world", 1 );
	Range r;
	r.start = { 0, 6 };
	r.end = { 0, 11 };
	doc.applyChange( r, "there" );
	EXPECT_EQ( doc.text(), "hello there" );
}
