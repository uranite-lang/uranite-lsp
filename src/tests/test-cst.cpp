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

#include <string>

#include <gtest/gtest.h>

#include <tree_sitter/api.h>

#include "uranite-lsp/cst/fold-provider.hpp"
#include "uranite-lsp/cst/highlight-provider.hpp"
#include "uranite-lsp/cst/language.hpp"
#include "uranite-lsp/cst/parse-session.hpp"
#include "uranite-lsp/cst/query-set.hpp"
#include "uranite-lsp/cst/symbol-provider.hpp"

using namespace uranite::lsp::cst;

namespace {

	void loadQueries( QuerySet& queries ) {
		EXPECT_TRUE( queries.load() ) << queries.lastError();
	}

} // namespace

TEST( CstTest, ParseSimpleFunction ) {
	ParseSession ps;
	ps.parse( 
		"function foo() -> Void:\n"
		"    return\n" 
	);
	TSNode root = ps.rootNode();
	EXPECT_FALSE( ts_node_is_null( root ) );
	EXPECT_STREQ( ts_node_type( root ), "source_file" );
}

TEST( CstTest, FoldProviderUsesFoldsQuery ) {
	ParseSession ps;
	ps.parse( 
		"function foo() -> Void:\n"
		"    if true:\n"
		"        return\n"
		"    return\n" 
	);
	QuerySet queries;
	loadQueries( queries );
	FoldProvider provider;
	std::vector<llvm::json::Value> folds = provider.provide( ps.rootNode(), queries );
	EXPECT_GE( folds.size(), 2u );
}

TEST( CstTest, SymbolProviderUsesTagsQuery ) {
	const std::string source = (
		"function foo() -> Void:\n"
		"    return\n"
		"\n"
		"class Bar:\n"
		"    pass\n"
	);
	ParseSession ps;
	ps.parse( source );
	QuerySet queries;
	loadQueries( queries );
	SymbolProvider provider;
	const std::vector<CstSymbol> symbols = provider.provide( source, ps.rootNode(), queries );

	bool foundFunction = false;
	bool foundClass = false;
	for( const CstSymbol& symbol : symbols ) {
		if( symbol.name == "foo" && symbol.capture == "definition.function" ) foundFunction = true;
		if( symbol.name == "Bar" && symbol.capture == "definition.class" ) foundClass = true;
	}
	EXPECT_TRUE( foundFunction );
	EXPECT_TRUE( foundClass );
}

TEST( CstTest, DocumentSymbolsAreHierarchical ) {
	const std::string source = (
		"class Bar:\n"
		"    public function foo() -> Void:\n"
		"        return\n"
	);
	ParseSession ps;
	ps.parse( source );
	QuerySet queries;
	loadQueries( queries );
	const std::vector<CstSymbol> symbols = SymbolProvider().provide( source, ps.rootNode(), queries );
	const llvm::json::Array documentSymbols = toDocumentSymbols( symbols );
	ASSERT_EQ( documentSymbols.size(), 1u );
	const llvm::json::Object* root = documentSymbols[ 0 ].getAsObject();
	ASSERT_NE( root, nullptr );
	EXPECT_EQ( root->getString( "name" ).value_or( "" ), "Bar" );
	const llvm::json::Array* children = root->getArray( "children" );
	ASSERT_NE( children, nullptr );
	ASSERT_EQ( children->size(), 1u );
	EXPECT_EQ( ( *children )[ 0 ].getAsObject()->getString( "name" ).value_or( "" ), "foo" );
}

TEST( CstTest, HighlightProviderNonEmpty ) {
	std::string src = "function foo() -> Void:\n    return\n";
	ParseSession ps;
	ps.parse( src );
	QuerySet queries;
	loadQueries( queries );
	HighlightProvider hp;
	std::vector<int> data = hp.provide( ps.tree(), src, queries.highlights() );
	EXPECT_FALSE( data.empty() );
	EXPECT_EQ( data.size() % 5, 0u );
}

TEST( CstTest, TypeAliasDefinitionMapsToStructSymbolKind23 ) {
	const std::string source = "type MyInt = I64\n";
	ParseSession ps;
	ps.parse( source );
	QuerySet queries;
	loadQueries( queries );
	const std::vector<CstSymbol> symbols = SymbolProvider().provide( source, ps.rootNode(), queries );

	bool foundTypeAlias = false;
	for( const CstSymbol& symbol : symbols ) {
		if( symbol.name == "MyInt" && symbol.capture == "definition.type" ) {
			foundTypeAlias = true;
			EXPECT_EQ( symbol.lspKind, 23 );
		}
	}
	EXPECT_TRUE( foundTypeAlias );

	const llvm::json::Array documentSymbols = toDocumentSymbols( symbols );
	ASSERT_EQ( documentSymbols.size(), 1u );
	const llvm::json::Object* root = documentSymbols[ 0 ].getAsObject();
	ASSERT_NE( root, nullptr );
	EXPECT_EQ( root->getString( "name" ).value_or( "" ), "MyInt" );
	const std::optional<int64_t> kind = root->getInteger( "kind" );
	ASSERT_TRUE( kind.has_value() );
	EXPECT_EQ( *kind, 23 );
}
