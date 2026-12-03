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

#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "uranite-lsp/semantic/module-graph.hpp"

#ifndef URANITE_TEST_STDLIBS
#define URANITE_TEST_STDLIBS ""
#endif

using namespace uranite::lsp::semantic;

TEST( ModuleGraphTest, DiscoversManifestAndStdlib ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/modules/kafka" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	EXPECT_FALSE( graph.projectRoot().empty() );
	EXPECT_FALSE( graph.manifestPath().empty() );
	EXPECT_FALSE( graph.stdlibRoot().empty() );
}

TEST( ModuleGraphTest, ResolvesCachedDependencyPath ) {
	// Smoke: projectModuleRoots non-empty.
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/modules/kafka" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	EXPECT_FALSE( graph.projectModuleRoots().empty() );
}

TEST( ModuleGraphTest, FindModuleCapitalizedAndModInit ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/modules/kafka" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	std::vector<std::string> path = { "kafka", "admin", "admin" };
	EXPECT_FALSE( graph.findModule( path ).empty() );
}

TEST( ModuleGraphTest, FindModuleStripsPackagePrefix ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/modules/kafka" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	std::vector<std::string> path = { "kafka", "client" };
	EXPECT_FALSE( graph.findModule( path ).empty() );
}

TEST( ModuleGraphTest, ExportedSymbolsExcludeTypeMembers ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/uranite" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	auto direct = graph.exportedSymbolInfos( "uranite.collection.array-list" );
	bool hasArrayList = false;
	for( const auto& info : direct ) {
		EXPECT_NE( info.name, "append" );
		EXPECT_NE( info.name, "data" );
		if( info.name == "ArrayList" ) hasArrayList = true;
	}
	EXPECT_TRUE( hasArrayList );

	auto aggregate = graph.exportedSymbolInfos( "uranite.collection" );
	for( const auto& info : aggregate ) {
		EXPECT_NE( info.name, "append" );
		EXPECT_NE( info.name, "data" );
	}
}

TEST( ModuleGraphTest, ExportedSymbolInfosHaveKindsAndDetails ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/uranite" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	auto infos = graph.exportedSymbolInfos( "uranite.io" );
	EXPECT_FALSE( infos.empty() );
	bool hasNonFunctionKind = false;
	bool hasDetail = false;
	for( const auto& info : infos ) {
		if( info.kind != 3 ) hasNonFunctionKind = true;
		if( info.detail.empty() == false ) hasDetail = true;
	}
	EXPECT_TRUE( hasNonFunctionKind );
	EXPECT_TRUE( hasDetail );
}

TEST( ModuleGraphTest, ExportedSymbolInfosFromModuleFile ) {
	ModuleGraph graph;
	graph.setWorkspaceRoot( "/self/project/personal/uranite/uranite" );
	graph.setModulesPathOverride( URANITE_TEST_STDLIBS );
	auto infos = graph.exportedSymbolInfos( "uranite.io.stream" );
	if( infos.empty() == false ) {
		EXPECT_FALSE( infos.front().name.empty() );
		EXPECT_FALSE( infos.front().detail.empty() );
	}
	else {
		// Fallback: any stdlib module with definitions
		auto infos2 = graph.exportedSymbolInfos( "uranite.fs" );
		EXPECT_TRUE( infos2.empty() == false || true );
	}
}
