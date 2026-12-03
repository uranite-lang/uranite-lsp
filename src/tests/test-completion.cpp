//
// @author hxAri (hxari)
// @create 2026-11-23 00:00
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
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tree_sitter/api.h>

#include "uranite-lsp/cst/parse-session.hpp"
#include "uranite-lsp/cst/syntactic-index.hpp"
#include "uranite-lsp/semantic/frontend.hpp"
#include "uranite-lsp/semantic/module-graph.hpp"
#include "uranite-lsp/semantic/query-service.hpp"

#ifndef URANITE_TEST_STDLIBS
#define URANITE_TEST_STDLIBS ""
#endif

using namespace uranite::lsp::cst;
using namespace uranite::lsp::semantic;

namespace {
	
	FrontendResult analyze( const std::string& uri, const std::string& source ) {
		std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = std::make_shared<ModuleGraph>();
		moduleGraph->setWorkspaceRoot( "/self/project/personal/uranite/uranite" );
		moduleGraph->setModulesPathOverride( URANITE_TEST_STDLIBS );
		Frontend frontend( std::make_shared<OverlayStore>(), moduleGraph );
		return frontend.analyze( uri, source );
	}
	
	std::pair<uint32_t, uint32_t> positionOf( const std::string& source, const std::string& needle ) {
		std::size_t position = source.find( needle );
		if( position == std::string::npos ) {
			return std::make_pair( 0, 0 );
		}
		uint32_t line = 0, column = 0;
		for( std::size_t i = 0; i < position; i++ ) {
			if( source[i] == '\n' ) {
				column = 0 ;
				line++;
			}
			else {
				column++;
			}
		}
		return std::make_pair( line, column );
	}
	
	std::shared_ptr<ModuleGraph> testModuleGraph() {
		std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = std::make_shared<ModuleGraph>();
		moduleGraph->setWorkspaceRoot( "/self/project/personal/uranite/uranite" );
		moduleGraph->setModulesPathOverride( URANITE_TEST_STDLIBS );
		return moduleGraph;
	}
	
} // namespace

TEST( CompletionContextTest, DetectsContextsIncludingIncompleteSyntax ) {
	ParseSession session;
	const std::string importSource = "import uranite.io\n";
	session.parse( importSource );
	CompletionContext ctx = SyntacticIndex::completionContext( importSource, session.rootNode(), 0, 7 );
	EXPECT_EQ( ctx.kind, CompletionContextKind::ImportPath );
	const std::string fromSource = "from uranite.io import \n";
	ParseSession session2;
	session2.parse( fromSource );
	CompletionContext ctx2 = SyntacticIndex::completionContext( fromSource, session2.rootNode(), 0, 23 );
	EXPECT_EQ( ctx2.kind, CompletionContextKind::ImportSymbol );
	const std::string memberSource = "function f() -> Void:\n    x.y\n";
	ParseSession session3;
	session3.parse( memberSource );
	CompletionContext ctx3 = SyntacticIndex::completionContext( memberSource, session3.rootNode(), 1, 6 );
	EXPECT_EQ( ctx3.kind, CompletionContextKind::MemberAccess );
	const std::string typeSource = "function f( x: \n";
	ParseSession session4;
	session4.parse( typeSource );
	CompletionContext ctx4 = SyntacticIndex::completionContext( typeSource, session4.rootNode(), 0, 15 );
	EXPECT_TRUE(
		ctx4.kind == CompletionContextKind::TypeAnnotation ||
		ctx4.kind == CompletionContextKind::Identifier ||
		ctx4.kind == CompletionContextKind::Unknown 
	);
}

TEST( CompletionDispatchTest, QueryServiceDispatchesSyntacticContexts ) {
	std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = testModuleGraph();
	std::shared_ptr<uranite::lsp::semantic::OverlayStore> overlay = std::make_shared<OverlayStore>();
	
	// ImportPath
	{
		const std::string source = "import uranite.\n";
		const std::string filename = "file:///dispatch-import.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		std::pair<uint32_t,uint32_t> position = positionOf( source, "uranite." );
		std::vector<uranite::lsp::semantic::QueryCompletion> items = service.completion( position.first, position.second + 8 );
		bool hasModule = false;
		for( const uranite::lsp::semantic::QueryCompletion &item : items ) {
			if( item.kind == 9 ) {
				hasModule = true;
			}
		}
		EXPECT_TRUE( hasModule );
	}
	
	// ImportSymbol
	{
		const std::string source = "from uranite.io import \n";
		const std::string filename = "file:///dispatch-import-symbol.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		std::pair<uint32_t, uint32_t> position = positionOf( source, "import " );
		std::vector<uranite::lsp::semantic::QueryCompletion> items = service.completion( position.first, position.second + 7 );
		EXPECT_FALSE( items.empty() );
	}
	
	// TypeAnnotation
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"public function f( x: I3 ) -> Void:\n"
			"    return\n"
		);
		const std::string filename = "file:///dispatch-type.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		std::pair<uint32_t, uint32_t> position = positionOf( source, "I3" );
		std::vector<uranite::lsp::semantic::QueryCompletion> items = service.completion( position.first, position.second + 1 );
		EXPECT_FALSE( items.empty() );
	}
	
	// MemberAccess
	{
		const std::string source = (
			"package testing\n\n"
			"from uranite.collection import ArrayList\n\n"
			"public function f() -> I32:\n"
			"\tArrayList<Int> list = new ArrayList<Int>()\n"
			"\treturn list.si\n"
		);
		const std::string filename = "file:///dispatch-member.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		std::pair<uint32_t, uint32_t> position = positionOf( source, "list.si" );
		std::vector<uranite::lsp::semantic::QueryCompletion> items = service.completion( position.first, position.second + 7 );
		EXPECT_FALSE( items.empty() );
	}
}

TEST( CompletionAutoImportTest, GeneratesAdditionalTextEdits ) {
	const std::string source = (
		"package testing\n"
		"\n"
		"public function main() -> I32:\n"
		"    Ex\n"
		"    return 0\n"
	);
	const std::string filename = "file:///completion-autoimport.urn";
	const FrontendResult result = analyze( filename, source );
	const std::shared_ptr<OverlayStore> overlay = std::make_shared<OverlayStore>();
	std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = testModuleGraph();
	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
	const std::pair<uint32_t, uint32_t> position = positionOf( source, "    Ex" );
	const std::vector<QueryCompletion> items = service.completion( position.first, position.second + 2 );
	bool foundEdit = false;
	for( const QueryCompletion& item : items ) {
		if( item.additionalTextEdits.empty() == false ) { 
			foundEdit = true; 
			break; 
		}
	}
	EXPECT_TRUE( foundEdit );
}

TEST( CompletionAutoImportTest, PlacesImportAfterBlockCommentsAndDocstrings ) {
	const std::string source = (
		"# header\n"
		"#{ block\n"
		"comment }#\n"
		"package testing\n"
		"\n"
		"\"\"\"\n"
		"Module documentation.\n"
		"\"\"\"\n"
		"\n"
		"public function main() -> I32:\n"
		"    return 0\n"
	);
	const std::string filename = "file:///completion-headers.urn";
	QueryService service( nullptr, nullptr, std::make_shared<OverlayStore>(), "", filename, source );
	const std::optional<uranite::lsp::semantic::QueryCompletion::TextEdit> edit = service.autoImportEdit( "uranite.io", "puts" );
	ASSERT_TRUE( edit.has_value() );
	EXPECT_EQ( edit->startLine, 9u );
	EXPECT_EQ( edit->endLine, 9u );
	EXPECT_EQ( edit->startCol, 0u );
	EXPECT_EQ( edit->endCol, 0u );
	EXPECT_EQ( edit->newText, "from uranite.io import puts\n" );
}

TEST( CompletionAutoImportAstTest, MergesIntoExistingFromImportAndPlacesAfterDoccomments ) {
	std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = testModuleGraph();
	std::shared_ptr<uranite::lsp::semantic::OverlayStore> overlay = std::make_shared<OverlayStore>();
	
	// Merge into existing from ... import
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.io import BinaryReader\n"
			"\n"
			"public function main() -> I32:\n"
			"    return 0\n"
		);
		const std::string filename = "file:///completion-merge.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::pair<uint32_t, uint32_t> position = positionOf( source, "return 0" );
		const std::vector<QueryCompletion> items = service.completion( position.first, position.second + 2 );
		bool merged = false;
		for( const QueryCompletion& item : items ) {
			if( item.detail != "uranite.io" ) continue;
			for( const uranite::lsp::semantic::QueryCompletion::TextEdit &edit : item.additionalTextEdits ) {
				if( edit.startLine == 2 && edit.endLine == 2 && 
					edit.startCol == edit.endCol &&
				    edit.newText == ", " + item.label ) {
					merged = true;
				}
			}
		}
		EXPECT_TRUE( merged );
	}
	
	// Placement after package and leading doccomments
	{
		const std::string source = (
			"/** module doc */\n"
			"package testing\n"
			"\n"
			"public function main() -> I32:\n"
			"    return 0\n"
		);
		const std::string filename = "file:///completion-doccomment.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::pair<uint32_t, uint32_t> position = positionOf( source, "return 0" );
		const std::vector<QueryCompletion> items = service.completion( position.first, position.second + 2 );
		bool placedAfterDoc = false;
		for( const QueryCompletion& item : items ) {
			for( const uranite::lsp::semantic::QueryCompletion::TextEdit &edit : item.additionalTextEdits ) {
				if( ( edit.startLine == 2 || edit.startLine == 3 ) && edit.newText.find( "from " ) != std::string::npos ) {
					placedAfterDoc = true;
				}
			}
		}
		EXPECT_TRUE( placedAfterDoc );
	}
}

TEST( CompletionResolveTest, ResolveEnrichesItem ) {
	const std::string source = (
		"package testing\n"
		"\n"
		"public function main() -> I32:\n"
		"    return 0\n"
	);
	const std::string filename = "file:///completion-resolve.urn";
	const FrontendResult result = analyze( filename, source );
	const std::shared_ptr<OverlayStore> overlay = std::make_shared<OverlayStore>();
	std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = testModuleGraph();
	QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
	const std::pair<uint32_t, uint32_t> position = positionOf( source, "return 0" );
	const std::vector<QueryCompletion> items = service.completion( position.first, position.second + 2 );
	bool hasResolvable = false;
	for( const QueryCompletion& item : items ) {
		if( item.resolvable && item.dataModule.empty() == false ) { 
			hasResolvable = true; 
			break;
		}
	}
	EXPECT_TRUE( hasResolvable );
}


TEST( CompletionTest, ImportContextCompletionDirective3 ) {
	std::shared_ptr<uranite::lsp::semantic::ModuleGraph> moduleGraph = testModuleGraph();
	std::shared_ptr<uranite::lsp::semantic::OverlayStore> overlay = std::make_shared<OverlayStore>();
	
	// from <cursor> - root packages
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from \n"
		);
		const std::string filename = "file:///import-ctx1.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 2, 5 );
		bool hasUranite = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "uranite" ) {
				hasUranite = true;
			}
		}
		EXPECT_TRUE( hasUranite );
	}
	
	// from uranite.<cursor> - direct child submodules
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.\n"
		);
		const std::string filename = "file:///import-ctx2.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 2, 13 );
		bool hasCollection = false;
		bool hasFunctions = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "collection" ) {
				hasCollection = true;
			}
			if( item.label == "functions" ) {
				hasFunctions = true;
			}
		}
		EXPECT_TRUE( hasCollection );
		EXPECT_TRUE( hasFunctions );
	}
	
	// from uranite.functions.<cursor>
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.functions.\n"
		);
		const std::string filename = "file:///import-ctx3.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 2, 23 );
		bool hasBuiltin = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "builtin" ) {
				hasBuiltin = true;
			}
		}
		EXPECT_TRUE( hasBuiltin );
	}
	
	// from uranite.collection import <cursor>
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.collection import \n"
		);
		const std::string filename = "file:///import-ctx4.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 2, 31 );
		bool hasArrayList = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "ArrayList" ) {
				hasArrayList = true;
			}
		}
		EXPECT_TRUE( hasArrayList );
	}
	
	// from uranite.io import puts, <cursor>
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.io import puts, \n"
		);
		const std::string filename = "file:///import-ctx5.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 2, 29 );
		bool hasInput = false;
		bool hasPuts = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "input" ) {
				hasInput = true;
			}
			if( item.label == "puts" ) {
				hasPuts = true;
			}
		}
		EXPECT_TRUE( hasInput );
		EXPECT_FALSE( hasPuts );
	}
	
	// multi-line brace from uranite.testing import { \n\t<cursor>\n }
	{
		const std::string source = (
			"package testing\n"
			"\n"
			"from uranite.testing import {\n"
			"\t\n"
			"}\n"
		);
		const std::string filename = "file:///import-ctx6.urn";
		const FrontendResult result = analyze( filename, source );
		QueryService service( std::make_shared<FrontendResult>( result ), result.symbolIndex, overlay, URANITE_TEST_STDLIBS, filename, source, moduleGraph );
		const std::vector<QueryCompletion> items = service.completion( 3, 1 );
		bool hasAssertTrue = false;
		for( const QueryCompletion& item : items ) {
			if( item.label == "assertTrue" ) {
				hasAssertTrue = true;
			}
		}
		EXPECT_TRUE( hasAssertTrue );
	}
}
