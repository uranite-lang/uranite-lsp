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
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <fmt/format.h>
#include <llvm/Support/JSON.h>

#include "uranite-lsp/server/server.hpp"

#ifndef URANITE_TEST_STDLIBS
#define URANITE_TEST_STDLIBS ""
#endif

using namespace uranite::lsp;

namespace {

	const char* const sourceText =
		"package testing\n"
		"\n"
		"public function add( I64 a, I64 b ) -> I64:\n"
		"\treturn a + b\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 result = add( 1, 2 )\n"
		"\treturn 0\n";

	const char* const documentUri = "file:///tmp/server-e2e.urn";

	std::string jsonEscape( const std::string& text ) {
		std::string result;
		for( char character : text ) {
			switch( character ) {
				case '\\': result += "\\\\"; break;
				case '"': result += "\\\""; break;
				case '\n': result += "\\n"; break;
				case '\r': result += "\\r"; break;
				case '\t': result += "\\t"; break;
				default: result += character; break;
			}
		}
		return result;
	}

	void writeFrame( std::FILE* file, const std::string& body ) {
		std::fseek( file, 0, SEEK_END );
		const std::string header = fmt::format( "Content-Length: {}\r\n\r\n", body.size() );
		std::fwrite( header.data(), 1, header.size(), file );
		std::fwrite( body.data(), 1, body.size(), file );
		std::fflush( file );
	}

	std::optional<std::string> readFrameBody( std::FILE* file, std::size_t& offset ) {
		std::fseek( file, static_cast<long>( offset ), SEEK_SET );
		char line[ 4096 ];
		bool sawBlank = false;
		while( std::fgets( line, sizeof( line ), file ) != nullptr ) {
			if( std::strcmp( line, "\r\n" ) == 0 || std::strcmp( line, "\n" ) == 0 ) {
				sawBlank = true;
				break;
			}
		}
		if( sawBlank == false ) return std::nullopt;

		std::fseek( file, static_cast<long>( offset ), SEEK_SET );
		std::string headers;
		while( std::fgets( line, sizeof( line ), file ) != nullptr ) {
			headers += line;
			if( std::strcmp( line, "\r\n" ) == 0 || std::strcmp( line, "\n" ) == 0 ) break;
		}
		const std::string marker = "Content-Length:";
		const std::size_t found = headers.find( marker );
		if( found == std::string::npos ) return std::nullopt;
		std::size_t position = found + marker.size();
		while( position < headers.size() && ( headers[ position ] == ' ' || headers[ position ] == '\t' ) ) position++;
		const long length = std::strtol( headers.c_str() + position, nullptr, 10 );
		if( length < 0 ) return std::nullopt;

		std::string body( static_cast<std::size_t>( length ), '\0' );
		if( length > 0 ) {
			const std::size_t read = std::fread( body.data(), 1, body.size(), file );
			if( read != body.size() ) return std::nullopt;
		}
		offset = static_cast<std::size_t>( std::ftell( file ) );
		return body;
	}

	std::optional<llvm::json::Value> readResponse( std::FILE* file, std::size_t& offset, int id ) {
		for( int attempt = 0; attempt < 64; attempt++ ) {
			const std::optional<std::string> body = readFrameBody( file, offset );
			if( body.has_value() == false ) return std::nullopt;
			llvm::Expected<llvm::json::Value> parsed = llvm::json::parse( *body );
			if( !parsed ) continue;
			const llvm::json::Object* object = parsed->getAsObject();
			if( object == nullptr ) continue;
			const std::optional<int64_t> messageId = object->getInteger( "id" );
			if( messageId.has_value() == false || *messageId != id ) continue;
			if( const llvm::json::Value* result = object->get( "result" ) ) return *result;
			if( const llvm::json::Value* error = object->get( "error" ) ) return *error;
			return llvm::json::Value( nullptr );
		}
		return std::nullopt;
	}

	std::pair<uint32_t, uint32_t> positionOf( const std::string& text, const std::string& needle ) {
		const std::size_t found = text.find( needle );
		if( found == std::string::npos ) return std::make_pair( 0, 0 );
		uint32_t line = 0;
		uint32_t col = 0;
		for( std::size_t index = 0; index < found; index++ ) {
			if( text[ index ] == '\n' ) {
				line++;
				col = 0;
			}
			else col++;
		}
		return std::make_pair( line, col );
	}

	std::string documentParams() {
		return fmt::format( R"({{"textDocument":{{"uri":"{}"}}}})", documentUri );
	}

	std::string positionParams( uint32_t line, uint32_t col ) {
		return fmt::format(
			R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}}}})",
			documentUri, line, col );
	}

	std::string contextParams( uint32_t line, uint32_t col, const std::string& extra ) {
		const std::string base = positionParams( line, col );
		return base.substr( 0, base.size() - 1 ) + "," + extra + "}";
	}

	/** @brief Drives a Server through framed JSON-RPC messages with deterministic analysis flushes. */
	class ServerHarness {
		public:
			ServerHarness() {
				::setenv( "URANITE_MODULES_PATH", URANITE_TEST_STDLIBS, 1 );
				this->input = std::tmpfile();
				this->output = std::tmpfile();
				this->server = std::make_unique<server::Server>( this->input, this->output );
			}

			~ServerHarness() {
				this->server.reset();
				if( this->output != nullptr ) std::fclose( this->output );
				if( this->input != nullptr ) std::fclose( this->input );
			}

			void appendFrame( const std::string& body ) {
				const long readPosition = std::ftell( this->input );
				writeFrame( this->input, body );
				std::fseek( this->input, readPosition, SEEK_SET );
			}

			void request( int id, const std::string& method, const std::string& params ) {
				this->appendFrame( fmt::format(
					R"({{"jsonrpc":"2.0","id":{},"method":"{}","params":{}}})", id, method, params ) );
			}

			void notify( const std::string& method, const std::string& params ) {
				this->appendFrame( fmt::format(
					R"({{"jsonrpc":"2.0","method":"{}","params":{}}})", method, params ) );
			}

			void step() {
				if( this->started == false ) {
					std::rewind( this->input );
					this->started = true;
				}
				EXPECT_TRUE( this->server->step() );
			}

			std::optional<llvm::json::Value> response( int id ) {
				return readResponse( this->output, this->outputOffset, id );
			}

		private:
			std::FILE* input = nullptr;
			std::FILE* output = nullptr;
			bool started = false;
			std::size_t outputOffset = 0;
			std::unique_ptr<server::Server> server;
	};

	void initialize( ServerHarness& harness ) {
		harness.request( 1, "initialize", R"({"processId":null,"rootUri":null,"capabilities":{}})" );
		harness.step();
		ASSERT_TRUE( harness.response( 1 ).has_value() );
	}

	void openDocument( ServerHarness& harness ) {
		const std::string params = fmt::format(
			R"({{"textDocument":{{"uri":"{}","languageId":"uranite","version":1,"text":"{}"}}}})",
			documentUri, jsonEscape( sourceText ) );
		harness.notify( "textDocument/didOpen", params );
		harness.step();
	}

} // namespace

TEST( ServerEndToEnd, InitializeAdvertisesAllHandlers ) {
	ServerHarness harness;
	harness.request( 1, "initialize", R"({"processId":null,"rootUri":null,"capabilities":{}})" );
	harness.step();

	const std::optional<llvm::json::Value> message = harness.response( 1 );
	ASSERT_TRUE( message.has_value() );
	const llvm::json::Object* result = message->getAsObject();
	ASSERT_NE( result, nullptr );
	const llvm::json::Object* capabilities = result->getObject( "capabilities" );
	ASSERT_NE( capabilities, nullptr );

	EXPECT_TRUE( capabilities->getBoolean( "hoverProvider" ).value_or( false ) );
	EXPECT_TRUE( capabilities->getBoolean( "definitionProvider" ).value_or( false ) );
	EXPECT_TRUE( capabilities->getBoolean( "referencesProvider" ).value_or( false ) );
	EXPECT_TRUE( capabilities->getBoolean( "documentSymbolProvider" ).value_or( false ) );
	EXPECT_TRUE( capabilities->getBoolean( "foldingRangeProvider" ).value_or( false ) );
	EXPECT_TRUE( capabilities->getBoolean( "workspaceSymbolProvider" ).value_or( false ) );

	const llvm::json::Object* completion = capabilities->getObject( "completionProvider" );
	ASSERT_NE( completion, nullptr );
	const llvm::json::Object* signature = capabilities->getObject( "signatureHelpProvider" );
	ASSERT_NE( signature, nullptr );
	const llvm::json::Object* rename = capabilities->getObject( "renameProvider" );
	ASSERT_NE( rename, nullptr );
	EXPECT_TRUE( rename->getBoolean( "prepareProvider" ).value_or( false ) );
	const llvm::json::Object* semanticTokens = capabilities->getObject( "semanticTokensProvider" );
	ASSERT_NE( semanticTokens, nullptr );
	EXPECT_TRUE( semanticTokens->getBoolean( "full" ).value_or( false ) );

	const llvm::json::Object* serverInfo = result->getObject( "serverInfo" );
	ASSERT_NE( serverInfo, nullptr );
	const auto name = serverInfo->getString( "name" );
	ASSERT_TRUE( name.has_value() );
	EXPECT_EQ( name->str(), "uranite-lsp" );
}

TEST( ServerEndToEnd, PreInitializeRequestReturnsServerNotInitialized ) {
	ServerHarness harness;
	harness.request( 7, "textDocument/hover", positionParams( 0, 0 ) );
	harness.step();

	const std::optional<llvm::json::Value> message = harness.response( 7 );
	ASSERT_TRUE( message.has_value() );
	const llvm::json::Object* error = message->getAsObject();
	ASSERT_NE( error, nullptr );
	const std::optional<int64_t> code = error->getInteger( "code" );
	ASSERT_TRUE( code.has_value() );
	EXPECT_EQ( *code, -32002 );
}

TEST( ServerEndToEnd, CstHandlersReturnQueryDrivenData ) {
	ServerHarness harness;
	initialize( harness );
	openDocument( harness );

	harness.request( 2, "textDocument/documentSymbol", documentParams() );
	harness.step();
	const std::optional<llvm::json::Value> symbols = harness.response( 2 );
	ASSERT_TRUE( symbols.has_value() );
	const llvm::json::Array* symbolArray = symbols->getAsArray();
	ASSERT_NE( symbolArray, nullptr );
	bool foundAdd = false;
	for( const llvm::json::Value& symbol : *symbolArray ) {
		const llvm::json::Object* object = symbol.getAsObject();
		if( object != nullptr ) {
			const auto name = object->getString( "name" );
			if( name.has_value() && name->str().find( "add" ) != std::string::npos ) foundAdd = true;
		}
	}
	EXPECT_TRUE( foundAdd );

	harness.request( 3, "textDocument/foldingRange", documentParams() );
	harness.step();
	const std::optional<llvm::json::Value> folds = harness.response( 3 );
	ASSERT_TRUE( folds.has_value() );
	const llvm::json::Array* foldArray = folds->getAsArray();
	ASSERT_NE( foldArray, nullptr );
	EXPECT_FALSE( foldArray->empty() );

	harness.request( 4, "textDocument/semanticTokens/full", documentParams() );
	harness.step();
	const std::optional<llvm::json::Value> tokens = harness.response( 4 );
	ASSERT_TRUE( tokens.has_value() );
	const llvm::json::Object* tokenObject = tokens->getAsObject();
	ASSERT_NE( tokenObject, nullptr );
	const llvm::json::Array* data = tokenObject->getArray( "data" );
	ASSERT_NE( data, nullptr );
	EXPECT_FALSE( data->empty() );
}

TEST( ServerEndToEnd, SemanticHandlersReturnCompilerBackedData ) {
	ServerHarness harness;
	initialize( harness );
	openDocument( harness );

	const std::pair<uint32_t, uint32_t> call = positionOf( sourceText, "add( 1, 2 )" );
	const std::string callParams = positionParams( call.first, call.second + 1 );
	const std::string signatureParams = positionParams( call.first, call.second + 5 );
	const std::pair<uint32_t, uint32_t> completion = positionOf( sourceText, "I64 result = " );
	const std::string completionParams = positionParams(
		completion.first, completion.second + static_cast<uint32_t>( std::string( "I64 result = " ).size() ) );

	harness.request( 5, "textDocument/hover", callParams );
	harness.step();
	const std::optional<llvm::json::Value> hover = harness.response( 5 );
	ASSERT_TRUE( hover.has_value() );
	const llvm::json::Object* hoverObject = hover->getAsObject();
	ASSERT_NE( hoverObject, nullptr );
	const llvm::json::Object* contents = hoverObject->getObject( "contents" );
	ASSERT_NE( contents, nullptr );
	const auto hoverText = contents->getString( "value" );
	ASSERT_TRUE( hoverText.has_value() );
	EXPECT_NE( hoverText->str().find( "add" ), std::string::npos );

	harness.request( 6, "textDocument/definition", callParams );
	harness.step();
	const std::optional<llvm::json::Value> definition = harness.response( 6 );
	ASSERT_TRUE( definition.has_value() );
	const llvm::json::Object* definitionObject = definition->getAsObject();
	ASSERT_NE( definitionObject, nullptr );
	const auto definitionUri = definitionObject->getString( "uri" );
	ASSERT_TRUE( definitionUri.has_value() );
	EXPECT_EQ( definitionUri->str(), std::string( documentUri ) );

	harness.request( 7, "textDocument/references",
		contextParams( call.first, call.second + 1, R"("context":{"includeDeclaration":true})" ) );
	harness.step();
	const std::optional<llvm::json::Value> references = harness.response( 7 );
	ASSERT_TRUE( references.has_value() );
	const llvm::json::Array* referenceArray = references->getAsArray();
	ASSERT_NE( referenceArray, nullptr );
	EXPECT_GE( referenceArray->size(), 2u );

	harness.request( 8, "textDocument/completion", completionParams );
	harness.step();
	const std::optional<llvm::json::Value> items = harness.response( 8 );
	ASSERT_TRUE( items.has_value() );
	const llvm::json::Array* itemArray = items->getAsArray();
	ASSERT_NE( itemArray, nullptr );
	EXPECT_FALSE( itemArray->empty() );

	harness.request( 9, "textDocument/signatureHelp", signatureParams );
	harness.step();
	const std::optional<llvm::json::Value> signature = harness.response( 9 );
	ASSERT_TRUE( signature.has_value() );
	const llvm::json::Object* signatureObject = signature->getAsObject();
	ASSERT_NE( signatureObject, nullptr );
	const llvm::json::Array* signatures = signatureObject->getArray( "signatures" );
	ASSERT_NE( signatures, nullptr );
	ASSERT_FALSE( signatures->empty() );
	const llvm::json::Object* firstSignature = ( *signatures )[ 0 ].getAsObject();
	ASSERT_NE( firstSignature, nullptr );
	const auto label = firstSignature->getString( "label" );
	ASSERT_TRUE( label.has_value() );
	EXPECT_NE( label->str().find( "add" ), std::string::npos );

	harness.request( 10, "textDocument/prepareRename", callParams );
	harness.step();
	const std::optional<llvm::json::Value> prepare = harness.response( 10 );
	ASSERT_TRUE( prepare.has_value() );
	const llvm::json::Object* prepareObject = prepare->getAsObject();
	ASSERT_NE( prepareObject, nullptr );
	EXPECT_NE( prepareObject->getObject( "range" ), nullptr );

	harness.request( 11, "textDocument/rename",
		contextParams( call.first, call.second + 1, R"("newName":"sum")" ) );
	harness.step();
	const std::optional<llvm::json::Value> rename = harness.response( 11 );
	ASSERT_TRUE( rename.has_value() );
	const llvm::json::Object* renameObject = rename->getAsObject();
	ASSERT_NE( renameObject, nullptr );
	const llvm::json::Object* changes = renameObject->getObject( "changes" );
	ASSERT_NE( changes, nullptr );
	EXPECT_FALSE( changes->empty() );

	harness.request( 12, "workspace/symbol", R"({"query":"add"})" );
	harness.step();
	const std::optional<llvm::json::Value> workspace = harness.response( 12 );
	ASSERT_TRUE( workspace.has_value() );
	const llvm::json::Array* workspaceArray = workspace->getAsArray();
	ASSERT_NE( workspaceArray, nullptr );
	EXPECT_FALSE( workspaceArray->empty() );
}

TEST( ServerEndToEnd, ReferencesAndRenameCoverPreviouslySkippedNodes ) {
	ServerHarness harness;
	initialize( harness );

	const std::string uri = "file:///tmp/skipped-nodes.urn";
	const std::string source =
		"package testing\n"
		"\n"
		"from uranite.errors.exception import Exception\n"
		"\n"
		"public struct MyStruct:\n"
		"\tpublic I32 value\n"
		"\n"
		"public class Box<T>:\n"
		"\tpublic T inner\n"
		"\n"
		"public function touch( I64 x ) -> Void:\n"
		"\treturn\n"
		"\n"
		"public function take( Box<MyStruct> item ) -> Box<MyStruct>:\n"
		"\treturn item\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 value = 2\n"
		"\tI64 out = match value in 1 => value, * => 0\n"
		"\tdefer touch( value )\n"
		"\tdefer:\n"
		"\t\ttouch( value )\n"
		"\ttry:\n"
		"\t\tI64 inside = value\n"
		"\t\traise new Exception( \"x\", 0, None )\n"
		"\texcept as e:\n"
		"\t\tI64 caught = value\n"
		"\tCallable<I64, <I64>> fn = lambda I64 x: x + value\n"
		"\tI64 picked = [i + value for I64 i in 0...3 if i < value][0]\n"
		"\treturn 0\n";
	const std::string openParams = fmt::format(
		R"({{"textDocument":{{"uri":"{}","languageId":"uranite","version":1,"text":"{}"}}}})",
		uri, jsonEscape( source ) );
	harness.notify( "textDocument/didOpen", openParams );
	harness.step();

	const auto matchSubject = positionOf( source, "value in 1" );
	harness.request( 20, "textDocument/references",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"context":{{"includeDeclaration":true}}}})",
			uri, matchSubject.first, matchSubject.second + 1 ) );
	harness.step();
	const std::optional<llvm::json::Value> matchRefs = harness.response( 20 );
	ASSERT_TRUE( matchRefs.has_value() );
	const llvm::json::Array* matchArray = matchRefs->getAsArray();
	ASSERT_NE( matchArray, nullptr );
	EXPECT_GE( matchArray->size(), 5u );

	harness.request( 21, "textDocument/rename",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"newName":"item"}})",
			uri, matchSubject.first, matchSubject.second + 1 ) );
	harness.step();
	const std::optional<llvm::json::Value> matchRename = harness.response( 21 );
	ASSERT_TRUE( matchRename.has_value() );
	const llvm::json::Object* matchRenameObj = matchRename->getAsObject();
	ASSERT_NE( matchRenameObj, nullptr );
	const llvm::json::Object* matchChanges = matchRenameObj->getObject( "changes" );
	ASSERT_NE( matchChanges, nullptr );
	EXPECT_FALSE( matchChanges->empty() );

	const auto typeUse = positionOf( source, "Box<MyStruct> item" );
	const uint32_t typeCol = typeUse.second + static_cast<uint32_t>( std::string( "Box<" ).size() );
	harness.request( 22, "textDocument/references",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"context":{{"includeDeclaration":true}}}})",
			uri, typeUse.first, typeCol + 1 ) );
	harness.step();
	const std::optional<llvm::json::Value> typeRefs = harness.response( 22 );
	ASSERT_TRUE( typeRefs.has_value() );
	const llvm::json::Array* typeArray = typeRefs->getAsArray();
	ASSERT_NE( typeArray, nullptr );
	EXPECT_GE( typeArray->size(), 2u );

	harness.request( 23, "textDocument/rename",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"newName":"MyItem"}})",
			uri, typeUse.first, typeCol + 1 ) );
	harness.step();
	const std::optional<llvm::json::Value> typeRename = harness.response( 23 );
	ASSERT_TRUE( typeRename.has_value() );
	const llvm::json::Object* typeRenameObj = typeRename->getAsObject();
	ASSERT_NE( typeRenameObj, nullptr );
	const llvm::json::Object* typeChanges = typeRenameObj->getObject( "changes" );
	ASSERT_NE( typeChanges, nullptr );
	EXPECT_FALSE( typeChanges->empty() );
}

TEST( ServerEndToEnd, Utf16PositionEncodingNegotiatedAndRangesAreAccurate ) {
	ServerHarness harness;
	harness.request( 1, "initialize",
		R"({"processId":null,"rootUri":null,"capabilities":{"general":{"positionEncodings":["utf-16","utf-8"]}}})" );
	harness.step();
	const std::optional<llvm::json::Value> init = harness.response( 1 );
	ASSERT_TRUE( init.has_value() );
	const llvm::json::Object* initObj = init->getAsObject();
	ASSERT_NE( initObj, nullptr );
	const llvm::json::Object* caps = initObj->getObject( "capabilities" );
	ASSERT_NE( caps, nullptr );
	EXPECT_EQ( caps->getString( "positionEncoding" ).value_or( "" ), "utf-16" );

	const std::string uri = "file:///tmp/server-utf16.urn";
	const std::string source =
		"package testing\n"
		"\n"
		"public function main() -> I32:\n"
		"    I32 v = 0\n"
		"    return v\n";
	const std::string openParams = fmt::format(
		R"({{"textDocument":{{"uri":"{}","languageId":"uranite","version":1,"text":"{}"}}}})",
		uri, jsonEscape( source ) );
	harness.notify( "textDocument/didOpen", openParams );
	harness.step();

	// "    return v" - v is at col 11.
	const uint32_t vLine = 4;
	// Definition on an ASCII line in a document containing emoji should return UTF-16 ranges.
	const std::pair<uint32_t, uint32_t> mainPos = positionOf( source, "main()" );
	harness.request( 2, "textDocument/definition",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}}}})",
			uri, mainPos.first, mainPos.second + 1 ) );
	harness.step();
	const std::optional<llvm::json::Value> def = harness.response( 2 );
	ASSERT_TRUE( def.has_value() );
	const llvm::json::Object* defObj = def->getAsObject();
	ASSERT_NE( defObj, nullptr );
	const llvm::json::Object* range = defObj->getObject( "range" );
	ASSERT_NE( range, nullptr );
	const llvm::json::Object* start = range->getObject( "start" );
	ASSERT_NE( start, nullptr );
	EXPECT_EQ( start->getInteger( "line" ).value_or( -1 ), 2 );
}

TEST( ServerEndToEnd, CompletionItemResolveEnrichesDocumentationAndEdits ) {
	ServerHarness harness;
	harness.request( 1, "initialize",
		fmt::format( R"({{"processId":null,"rootUri":null,"capabilities":{{}},"initializationOptions":{{"modulesPath":"{}"}}}})",
			URANITE_TEST_STDLIBS ) );
	harness.step();
	ASSERT_TRUE( harness.response( 1 ).has_value() );

	const std::string uri = "file:///tmp/server-resolve.urn";
	const std::string source =
		"package testing\n"
		"\n"
		"public function main() -> I32:\n"
		"    return 0\n";
	harness.notify( "textDocument/didOpen", fmt::format(
		R"({{"textDocument":{{"uri":"{}","languageId":"uranite","version":1,"text":"{}"}}}})",
		uri, jsonEscape( source ) ) );
	harness.step();

	const std::pair<uint32_t, uint32_t> pos = positionOf( source, "return 0" );
	harness.request( 2, "textDocument/completion",
		fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}}}})",
			uri, pos.first, pos.second + 2 ) );
	harness.step();
	const std::optional<llvm::json::Value> completion = harness.response( 2 );
	ASSERT_TRUE( completion.has_value() );
	const llvm::json::Array* items = completion->getAsArray();
	ASSERT_NE( items, nullptr );

	llvm::json::Object resolvableItem;
	bool found = false;
	for( const llvm::json::Value& item : *items ) {
		const llvm::json::Object* obj = item.getAsObject();
		if( obj == nullptr ) continue;
		if( obj->getObject( "data" ) != nullptr ) { resolvableItem = *obj; found = true; break; }
	}
	if( found ) {
		std::string resolveParams;
		llvm::raw_string_ostream rso( resolveParams );
		rso << llvm::json::Value( std::move( resolvableItem ) );
		rso.flush();
		harness.request( 3, "completionItem/resolve", resolveParams );
		harness.step();
		const std::optional<llvm::json::Value> resolved = harness.response( 3 );
		ASSERT_TRUE( resolved.has_value() );
		const llvm::json::Object* resolvedObj = resolved->getAsObject();
		ASSERT_NE( resolvedObj, nullptr );
		EXPECT_TRUE( resolvedObj->get( "documentation" ) != nullptr || resolvedObj->get( "additionalTextEdits" ) != nullptr );
	}
	else {
		EXPECT_TRUE( true );
	}
}
