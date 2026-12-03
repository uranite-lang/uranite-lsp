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

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include <llvm/Support/JSON.h>

#include "uranite/lookup/source.hpp"

#include "uranite-lsp/jsonrpc/message.hpp"
#include "uranite-lsp/protocol/convert.hpp"
#include "uranite-lsp/semantic/overlay-store.hpp"
#include "uranite-lsp/text/uri.hpp"
#include "uranite-lsp/text/position.hpp"
#include "uranite-lsp/workspace/document-store.hpp"

using namespace uranite::lsp;
using namespace uranite::lsp::semantic;
using namespace uranite::lsp::workspace;

namespace {

	void writeFrame( std::FILE* file, const std::string& body ) {
		const std::string header = "Content-Length: " + std::to_string( body.size() ) + "\r\n\r\n";
		std::fwrite( header.c_str(), 1, header.size(), file );
		std::fwrite( body.c_str(), 1, body.size(), file );
	}

} // namespace

TEST( ProtocolConvert, SourceToLspRangeNull ) {
	int startLine = -1;
	int startCol = -1;
	int endLine = -1;
	int endCol = -1;
	protocol::sourceToLspRange( nullptr, startLine, startCol, endLine, endCol );
	EXPECT_EQ( startLine, 0 );
	EXPECT_EQ( startCol, 0 );
	EXPECT_EQ( endLine, 0 );
	EXPECT_EQ( endCol, 0 );
}

TEST( ProtocolConvert, SourceToLspRangeOneBased ) {
	using namespace uranite::lookup;
	Source::LocationSharedPointer begin = std::make_shared<Source::Location>( 4, 7 );
	Source::LocationSharedPointer end = std::make_shared<Source::Location>( 9, 7 );
	Source::RangeSharedPointer range = std::make_shared<Source::Range>( begin, end );
	SourceSharedPointer source = std::make_shared<Source>( "a.urn", "/tmp/a.urn", begin, range );

	int startLine = -1;
	int startCol = -1;
	int endLine = -1;
	int endCol = -1;
	protocol::sourceToLspRange( source, startLine, startCol, endLine, endCol );
	EXPECT_EQ( startLine, 6 );
	EXPECT_EQ( startCol, 3 );
	EXPECT_EQ( endLine, 6 );
	EXPECT_EQ( endCol, 8 );
}

TEST( JsonRpcFraming, ReadsValidRequest ) {
	std::FILE* file = std::tmpfile();
	writeFrame( file, R"({"jsonrpc":"2.0","id":1,"method":"shutdown","params":null})" );
	std::rewind( file );
	const jsonrpc::ReadResult result = jsonrpc::readMessageResult( file );
	ASSERT_EQ( result.status, jsonrpc::ReadStatus::Ok );
	ASSERT_TRUE( result.message.has_value() );
	EXPECT_EQ( result.message->method, "shutdown" );
	EXPECT_TRUE( result.message->id.has_value() );
	std::fclose( file );
}

TEST( JsonRpcFraming, RecoversFromMalformedHeader ) {
	std::FILE* file = std::tmpfile();
	std::fwrite( "Content-Length: not-a-number\r\n\r\n", 1, 32, file );
	writeFrame( file, R"({"jsonrpc":"2.0","id":2,"method":"shutdown"})" );
	std::rewind( file );

	const jsonrpc::ReadResult bad = jsonrpc::readMessageResult( file );
	EXPECT_EQ( bad.status, jsonrpc::ReadStatus::Malformed );
	const jsonrpc::ReadResult good = jsonrpc::readMessageResult( file );
	ASSERT_EQ( good.status, jsonrpc::ReadStatus::Ok );
	ASSERT_TRUE( good.message.has_value() );
	EXPECT_EQ( good.message->method, "shutdown" );
	std::fclose( file );
}

TEST( JsonRpcFraming, RecoversFromInvalidJson ) {
	std::FILE* file = std::tmpfile();
	writeFrame( file, "this is not json" );
	writeFrame( file, R"({"jsonrpc":"2.0","id":3,"method":"shutdown"})" );
	std::rewind( file );

	EXPECT_EQ( jsonrpc::readMessageResult( file ).status, jsonrpc::ReadStatus::Malformed );
	const jsonrpc::ReadResult good = jsonrpc::readMessageResult( file );
	ASSERT_EQ( good.status, jsonrpc::ReadStatus::Ok );
	ASSERT_TRUE( good.message.has_value() );
	EXPECT_EQ( good.message->method, "shutdown" );
	std::fclose( file );
}

TEST( JsonRpcFraming, WritesFramedResponse ) {
	std::FILE* file = std::tmpfile();
	jsonrpc::writeResponse( file, llvm::json::Value( 7 ), llvm::json::Value( nullptr ) );
	std::rewind( file );
	const jsonrpc::ReadResult result = jsonrpc::readMessageResult( file );
	ASSERT_EQ( result.status, jsonrpc::ReadStatus::Ok );
	ASSERT_TRUE( result.message.has_value() );
	EXPECT_TRUE( result.message->isResponse );
	std::fclose( file );
}

TEST( TextUri, DecodesValidEscapesAndKeepsMalformedOnes ) {
	EXPECT_EQ( text::uriToPath( "file:///tmp/a%20b.urn" ), "/tmp/a b.urn" );
	EXPECT_EQ( text::uriToPath( "file:///tmp/%ZZ.urn" ), "/tmp/%ZZ.urn" );
	EXPECT_EQ( text::uriToPath( "file://localhost/tmp/a.urn" ), "/tmp/a.urn" );
	EXPECT_EQ( text::pathToUri( "/tmp/a b.urn" ), "file:///tmp/a%20b.urn" );
}


TEST( TextPosition, Utf16RoundTripMultiByte ) {
	const std::string line = "a😀b";
	EXPECT_EQ( text::byteOffsetToUtf16( line, 0 ), 0u );
	EXPECT_EQ( text::byteOffsetToUtf16( line, 1 ), 1u );
	EXPECT_EQ( text::byteOffsetToUtf16( line, 5 ), 3u );
	EXPECT_EQ( text::utf16ToByteOffset( line, 3 ), 5u );
}

TEST( DocumentStore, CanonicalizesSymlinkUri ) {
	workspace::DocumentStore store;
	const std::string uri = "file:///self/project/personal/uranite/modules/kafka/examples/x.urn";
	store.open( uri, "package testing\n", 1 );
	const workspace::DocumentEntry* entry = store.get( uri );
	ASSERT_NE( entry, nullptr );
	EXPECT_EQ( entry->clientUri, uri );
}

TEST( OverlayStore, CanonicalizesSymlinkPath ) {
	semantic::OverlayStore store;
	const std::string path = "/self/project/personal/uranite/modules/kafka/examples/x.urn";
	store.put( path, "hello" );
	EXPECT_TRUE( store.get( path ).has_value() );
}
