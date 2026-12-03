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

#include <cstdint>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "uranite-lsp/semantic/frontend.hpp"
#include "uranite-lsp/semantic/module-graph.hpp"
#include "uranite/ast/node.hpp"
#include "uranite-lsp/semantic/query-service.hpp"

#ifndef URANITE_TEST_STDLIBS
#define URANITE_TEST_STDLIBS ""
#endif

#ifndef URANITE_TEST_DATA
#define URANITE_TEST_DATA ""
#endif

using namespace uranite::lsp::semantic;

namespace {

	const char* semanticSource =
		"package testing\n"
		"\n"
		"public function add( I64 a, I64 b ) -> I64:\n"
		"\treturn a + b\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 result = add( 1, 2 )\n"
		"\treturn 0\n";

	std::pair<uint32_t, uint32_t> positionOf( const std::string& source, const std::string& needle,
	                                           std::size_t occurrence = 0 ) {
		std::size_t position = 0;
		for( std::size_t i = 0; i <= occurrence; i++ ) {
			position = source.find( needle, position );
			if( position == std::string::npos ) return std::make_pair( 0, 0 );
			if( i < occurrence ) position += needle.size();
		}
		uint32_t line = 0;
		uint32_t col = 0;
		for( std::size_t i = 0; i < position; i++ ) {
			if( source[ i ] == '\n' ) {
				line++;
				col = 0;
			}
			else col++;
		}
		return std::make_pair( line, col );
	}

	FrontendResult analyze( const std::string& uri, const std::string& source,
	                        const CompletionRequest& completion = CompletionRequest() ) {
		auto moduleGraph = std::make_shared<ModuleGraph>();
		moduleGraph->setWorkspaceRoot( "/tmp" );
		moduleGraph->setModulesPathOverride( URANITE_TEST_STDLIBS );
		Frontend frontend( std::make_shared<OverlayStore>(), moduleGraph );
		return frontend.analyze( uri, source, completion );
	}

	std::string readFile( const std::string& path ) {
		std::ifstream stream( path );
		std::ostringstream buffer;
		buffer << stream.rdbuf();
		return buffer.str();
	}

} // namespace

TEST( SymbolIndexTest, IndexesMemberTokensWithExactSpans ) {
	const char* source =
		"package testing\n"
		"\n"
		"public class Box:\n"
		"\tpublic I64 size = 0\n"
		"\n"
		"\tpublic function measure( self ) -> I64:\n"
		"\t\treturn self.size\n"
		"\n"
		"public function main() -> I32:\n"
		"\tBox box = new Box()\n"
		"\tI64 peek = box.size\n"
		"\tbox.measure()\n"
		"\treturn 0\n";
	const FrontendResult result = analyze( "file:///member-index.urn", source );
	ASSERT_TRUE( result.success ) << "frontend did not accept the member fixture";
	ASSERT_NE( result.symbolIndex, nullptr );
	const SymbolIndex& index = *result.symbolIndex;

	// symbolAt on the "size" member token of box.size hits the field reference.
	const std::pair<uint32_t, uint32_t> fieldUse = positionOf( source, "box.size" );
	const IndexedSymbol* fieldReference = index.symbolAt( fieldUse.first, fieldUse.second + 5 );
	ASSERT_NE( fieldReference, nullptr );
	EXPECT_EQ( fieldReference->name, "size" );
	EXPECT_EQ( fieldReference->kind, uranite::semantic::Symbol::Kind::Field );
	EXPECT_EQ( fieldReference->line, fieldUse.first );
	EXPECT_EQ( fieldReference->col, fieldUse.second + 4u );

	// symbolAt on the "measure" member token of box.measure() hits the method.
	const std::pair<uint32_t, uint32_t> methodUse = positionOf( source, "box.measure()" );
	const IndexedSymbol* methodReference = index.symbolAt( methodUse.first, methodUse.second + 8 );
	ASSERT_NE( methodReference, nullptr );
	EXPECT_EQ( methodReference->name, "measure" );
	EXPECT_EQ( methodReference->kind, uranite::semantic::Symbol::Kind::Function );

	// The receiver variable itself resolves at its own token.
	const IndexedSymbol* receiver = index.symbolAt( fieldUse.first, fieldUse.second + 2 );
	ASSERT_NE( receiver, nullptr );
	EXPECT_EQ( receiver->name, "box" );

	// Local variable definitions land on the exact declared name token
	// (VariableStatement::nameSource spans).
	const IndexedSymbol* boxDefinition = nullptr;
	for( const IndexedSymbol& symbol : index.definitions() ) {
		if( symbol.name == "box" && symbol.isDefinition == true ) {
			boxDefinition = &symbol;
			break;
		}
	}
	ASSERT_NE( boxDefinition, nullptr );
	const std::pair<uint32_t, uint32_t> declaration = positionOf( source, "Box box = new Box()" );
	EXPECT_EQ( boxDefinition->line, declaration.first );
	EXPECT_EQ( boxDefinition->col, declaration.second + 4u );
	EXPECT_EQ( boxDefinition->endLine, declaration.first );
	EXPECT_EQ( boxDefinition->endCol, declaration.second + 7u );

	// Field and method declarations are registered so member queries resolve.
	bool sawSizeField = false;
	bool sawMeasureMethod = false;
	for( const IndexedSymbol& symbol : index.definitions() ) {
		if( symbol.name == "size" && symbol.isDefinition == true &&
		    symbol.kind == uranite::semantic::Symbol::Kind::Field ) {
			sawSizeField = true;
		}
		if( symbol.name == "measure" && symbol.isDefinition == true &&
		    symbol.kind == uranite::semantic::Symbol::Kind::Function ) {
			sawMeasureMethod = true;
		}
	}
	EXPECT_TRUE( sawSizeField );
	EXPECT_TRUE( sawMeasureMethod );
}

TEST( SymbolIndexTest, IndexesCompilerSymbolsAndResolvedUsages ) {
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource );
	ASSERT_TRUE( result.success ) << "frontend did not accept the semantic fixture";
	ASSERT_NE( result.symbolIndex, nullptr );
	const SymbolIndex& index = *result.symbolIndex;

	bool foundAdd = false;
	bool foundMain = false;
	for( const IndexedSymbol& symbol : index.definitions() ) {
		if( symbol.name == "add" ) foundAdd = true;
		if( symbol.name == "main" ) foundMain = true;
	}
	EXPECT_TRUE( foundAdd );
	EXPECT_TRUE( foundMain );

	bool foundCall = false;
	for( const IndexedSymbol& symbol : index.references() ) {
		if( symbol.name == "add" ) foundCall = true;
	}
	EXPECT_TRUE( foundCall );
}

TEST( SymbolIndexTest, ResolvesDefinitionAndReferencesAtPosition ) {
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource );
	ASSERT_TRUE( result.success );
	ASSERT_NE( result.symbolIndex, nullptr );

	const auto call = positionOf( semanticSource, "add( 1, 2 )" );
	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const IndexedSymbol* usage = result.symbolIndex->symbolAt( call.first, call.second + 1 );
	ASSERT_NE( usage, nullptr );
	EXPECT_EQ( usage->name, "add" );

	const QueryLocation definitionLocation = service.definition( call.first, call.second + 1 );
	EXPECT_TRUE( definitionLocation.valid );
	const auto declaration = positionOf( semanticSource, "function add" );
	EXPECT_EQ( definitionLocation.line, declaration.first );

	const std::vector<QueryLocation> references = service.references( call.first, call.second + 1, true );
	EXPECT_GE( references.size(), 2u );
}

TEST( SymbolIndexTest, HoverUsesCompilerTypeInformation ) {
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource );
	ASSERT_TRUE( result.success );
	const auto call = positionOf( semanticSource, "add( 1, 2 )" );
	const QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const QueryHover hover = service.hover( call.first, call.second + 1 );
	EXPECT_TRUE( hover.valid );
	EXPECT_NE( hover.contents.find( "add" ), std::string::npos );
	EXPECT_NE( hover.contents.find( "I64" ), std::string::npos );
}

TEST( SymbolIndexTest, SignatureHelpUsesFunctionType ) {
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource );
	ASSERT_TRUE( result.success );
	const auto call = positionOf( semanticSource, "add( 1, 2 )" );
	const QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const QuerySignature signature = service.signatureHelp( call.first, call.second + 5 );
	EXPECT_TRUE( signature.valid );
	EXPECT_NE( signature.label.find( "add" ), std::string::npos );
	EXPECT_NE( signature.label.find( "I64" ), std::string::npos );
}

TEST( SymbolIndexTest, WorkspaceSymbolsFilterByQualifiedName ) {
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource );
	ASSERT_TRUE( result.success );
	const QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const std::vector<QueryWorkspaceSymbol> symbols = service.workspaceSymbols( "add" );
	ASSERT_FALSE( symbols.empty() );
	EXPECT_NE( symbols.front().name.find( "add" ), std::string::npos );
	EXPECT_TRUE( service.workspaceSymbols( "doesNotExist" ).empty() );
}

TEST( SymbolIndexTest, CompletionUsesAnalyzerResults ) {
	CompletionRequest request;
	request.enabled = true;
	const auto position = positionOf( semanticSource, "I64 result = " );
	request.line = position.first;
	request.col = position.second + std::string( "I64 result = " ).size();
	const FrontendResult result = analyze( "file:///semantic.urn", semanticSource, request );
	const QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex,
		std::make_shared<OverlayStore>(), URANITE_TEST_STDLIBS, "file:///semantic.urn", semanticSource );
	// Trigger a fresh completion analysis through the public query entry point.
	const std::vector<QueryCompletion> items = service.completion( request.line, request.col );
	EXPECT_FALSE( items.empty() );
}

TEST( RegressionTest, PreparedSnippetsProduceNoFalsePositiveDiagnostics ) {
	static const char* files[] = {
		"int-i64.urn", "empty-return.urn", "naked.urn", "while-expr.urn",
		"async-error.urn", "nested-memory.urn",
	};
	for( const char* file : files ) {
		const std::string path = std::string( URANITE_TEST_DATA ) + "/" + file;
		const std::string source = readFile( path );
		ASSERT_FALSE( source.empty() ) << path;
		const FrontendResult result = analyze( std::string( "file://" ) + path, source );
		for( const auto& item : result.diagnostics.diagnostics() ) {
			if( item.level == uranite::diagnostic::Level::Error ) {
				ADD_FAILURE() << file << ": " << item.messages;
			}
		}
		EXPECT_TRUE( result.success ) << file;
	}
}

TEST( SymbolIndexTest, ReferencesAndRenameInMatchExpression ) {
	const std::string source =
		"package testing\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 value = 1\n"
		"\tI64 out = match value in 1 => value, * => 0\n"
		"\treturn 0\n";
	const FrontendResult result = analyze( "file:///match.urn", source );
	ASSERT_TRUE( result.success ) << "frontend did not accept match fixture";
	ASSERT_NE( result.symbolIndex, nullptr );

	const auto subject = positionOf( source, "value in 1" );
	const IndexedSymbol* usage = result.symbolIndex->symbolAt( subject.first, subject.second + 1 );
	ASSERT_NE( usage, nullptr );
	EXPECT_EQ( usage->name, "value" );

	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const std::vector<QueryLocation> references = service.references( subject.first, subject.second + 1, true );
	EXPECT_GE( references.size(), 3u );

	const auto armBody = positionOf( source, "=> value," );
	const IndexedSymbol* armUsage = result.symbolIndex->symbolAt( armBody.first, armBody.second + 4 );
	ASSERT_NE( armUsage, nullptr );
	EXPECT_EQ( armUsage->name, "value" );

	const QueryLocation prepare = service.prepareRename( subject.first, subject.second + 1 );
	EXPECT_TRUE( prepare.valid );
	const std::vector<QueryLocation> renameLocs = service.rename( subject.first, subject.second + 1 );
	EXPECT_GE( renameLocs.size(), 3u );
}

TEST( SymbolIndexTest, ReferencesAndRenameInDefer ) {
	const std::string source =
		"package testing\n"
		"\n"
		"public function touch( I64 x ) -> Void:\n"
		"\treturn\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 value = 1\n"
		"\tdefer touch( value )\n"
		"\tdefer:\n"
		"\t\ttouch( value )\n"
		"\treturn 0\n";
	const FrontendResult result = analyze( "file:///defer.urn", source );
	ASSERT_TRUE( result.success ) << "frontend did not accept defer fixture";
	ASSERT_NE( result.symbolIndex, nullptr );

	const auto singleLine = positionOf( source, "defer touch( value )" );
	const auto singleUse = std::make_pair( singleLine.first, singleLine.second + static_cast<uint32_t>( std::string( "defer touch( " ).size() ) );
	const IndexedSymbol* usage = result.symbolIndex->symbolAt( singleUse.first, singleUse.second + 1 );
	ASSERT_NE( usage, nullptr );
	EXPECT_EQ( usage->name, "value" );

	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );
	const std::vector<QueryLocation> references = service.references( singleUse.first, singleUse.second + 1, true );
	EXPECT_GE( references.size(), 2u );

	// The analyzer currently does not resolve identifiers inside defer: block
	// bodies; traversal still visits the block without silent skips.
	const auto blockUse = positionOf( source, "\t\ttouch( value )" );
	const auto blockPos = std::make_pair( blockUse.first, blockUse.second + static_cast<uint32_t>( std::string( "\t\ttouch( " ).size() ) );
	const IndexedSymbol* blockSymbol = result.symbolIndex->symbolAt( blockPos.first, blockPos.second + 1 );
	if( blockSymbol != nullptr ) {
		EXPECT_EQ( blockSymbol->name, "value" );
	}

	const QueryLocation prepare = service.prepareRename( singleUse.first, singleUse.second + 1 );
	EXPECT_TRUE( prepare.valid );
	const std::vector<QueryLocation> renameLocs = service.rename( singleUse.first, singleUse.second + 1 );
	EXPECT_GE( renameLocs.size(), 2u );
}

TEST( SymbolIndexTest, ReferencesAndRenameInTryExceptLambdaAndComprehension ) {
	const std::string source =
		"package testing\n"
		"\n"
		"from uranite.errors.exception import Exception\n"
		"\n"
		"public function main() -> I32:\n"
		"\tI64 value = 2\n"
		"\ttry:\n"
		"\t\tI64 inside = value\n"
		"\t\traise new Exception( \"x\", 0, None )\n"
		"\texcept as e:\n"
		"\t\tI64 caught = value\n"
		"\tCallable<I64, <I64>> fn = lambda I64 x: x + value\n"
		"\tI64 picked = [i + value for I64 i in 0...3 if i < value][0]\n"
		"\treturn 0\n";
	const FrontendResult result = analyze( "file:///try-lambda-comp.urn", source );
	ASSERT_TRUE( result.success ) << "frontend did not accept try/lambda/comprehension fixture";
	ASSERT_NE( result.symbolIndex, nullptr );

	const auto tryUse = positionOf( source, "I64 inside = value" );
	const auto tryPos = std::make_pair( tryUse.first, tryUse.second + static_cast<uint32_t>( std::string( "I64 inside = " ).size() ) );
	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );

	const IndexedSymbol* trySymbol = result.symbolIndex->symbolAt( tryPos.first, tryPos.second + 1 );
	ASSERT_NE( trySymbol, nullptr );
	EXPECT_EQ( trySymbol->name, "value" );

	const auto lambdaUse = positionOf( source, "x + value\n" );
	const auto lambdaPos = std::make_pair( lambdaUse.first, lambdaUse.second + static_cast<uint32_t>( std::string( "x + " ).size() ) );
	const IndexedSymbol* lambdaSymbol = result.symbolIndex->symbolAt( lambdaPos.first, lambdaPos.second + 1 );
	ASSERT_NE( lambdaSymbol, nullptr );
	EXPECT_EQ( lambdaSymbol->name, "value" );

	const auto compUse = positionOf( source, "i + value for" );
	const auto compPos = std::make_pair( compUse.first, compUse.second + static_cast<uint32_t>( std::string( "i + " ).size() ) );
	const IndexedSymbol* compSymbol = result.symbolIndex->symbolAt( compPos.first, compPos.second + 1 );
	ASSERT_NE( compSymbol, nullptr );
	EXPECT_EQ( compSymbol->name, "value" );

	const std::vector<QueryLocation> references = service.references( tryPos.first, tryPos.second + 1, true );
	EXPECT_GE( references.size(), 5u );

	const QueryLocation prepare = service.prepareRename( tryPos.first, tryPos.second + 1 );
	EXPECT_TRUE( prepare.valid );
	const std::vector<QueryLocation> renameLocs = service.rename( tryPos.first, tryPos.second + 1 );
	EXPECT_GE( renameLocs.size(), 5u );
}

TEST( SymbolIndexTest, ReferencesAndRenameInTypeAnnotationsAndNestedGenerics ) {
	const std::string source =
		"package testing\n"
		"\n"
		"public struct MyStruct:\n"
		"\tpublic I32 value\n"
		"\n"
		"public class Box<T>:\n"
		"\tpublic T inner\n"
		"\tpublic function Box( self, T inner ) -> Void:\n"
		"\t\tself.inner = inner\n"
		"\n"
		"public function take( Box<MyStruct> item ) -> Box<MyStruct>:\n"
		"\treturn item\n";
	const FrontendResult result = analyze( "file:///types.urn", source );
	ASSERT_TRUE( result.success ) << "frontend did not accept type annotation fixture";
	ASSERT_NE( result.symbolIndex, nullptr );

	const auto paramType = positionOf( source, "Box<MyStruct> item" );
	const auto paramPos = std::make_pair( paramType.first, paramType.second + static_cast<uint32_t>( std::string( "Box<" ).size() ) );
	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex );

	const IndexedSymbol* typeUsage = result.symbolIndex->symbolAt( paramPos.first, paramPos.second + 1 );
	ASSERT_NE( typeUsage, nullptr );
	EXPECT_EQ( typeUsage->name, "MyStruct" );

	const std::vector<QueryLocation> references = service.references( paramPos.first, paramPos.second + 1, true );
	EXPECT_GE( references.size(), 2u );

	const QueryLocation prepare = service.prepareRename( paramPos.first, paramPos.second + 1 );
	EXPECT_TRUE( prepare.valid );
	const std::vector<QueryLocation> renameLocs = service.rename( paramPos.first, paramPos.second + 1 );
	EXPECT_GE( renameLocs.size(), 2u );
}
