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

#include <atomic>
#include <chrono>

#include <gtest/gtest.h>

#include "uranite-lsp/workspace/analysis-scheduler.hpp"

using namespace uranite::lsp::workspace;

namespace {

	const AnalysisScheduler::Duration slowDebounce = std::chrono::milliseconds( 80 );

} // namespace

TEST( AnalysisSchedulerTest, DebouncesToLatestTask ) {
	AnalysisScheduler scheduler;
	std::atomic<int> firstCalls( 0 );
	std::atomic<int> secondCalls( 0 );

	const uint64_t first = scheduler.schedule( "file:///a.urn", [ &firstCalls ]( uint64_t ) { firstCalls++; }, slowDebounce );
	const uint64_t second = scheduler.schedule( "file:///a.urn", [ &secondCalls ]( uint64_t ) { secondCalls++; }, slowDebounce );
	EXPECT_GT( second, first );
	EXPECT_EQ( scheduler.currentGeneration( "file:///a.urn" ), second );

	scheduler.flush();
	EXPECT_EQ( firstCalls.load(), 0 );
	EXPECT_EQ( secondCalls.load(), 1 );
}

TEST( AnalysisSchedulerTest, CancelInvalidatesPendingTask ) {
	AnalysisScheduler scheduler;
	std::atomic<int> calls( 0 );
	scheduler.schedule( "file:///b.urn", [ &calls ]( uint64_t ) { calls++; }, slowDebounce );
	scheduler.cancel( "file:///b.urn" );
	scheduler.flush();
	EXPECT_EQ( calls.load(), 0 );
}

TEST( AnalysisSchedulerTest, DifferentDocumentsRunIndependently ) {
	AnalysisScheduler scheduler;
	std::atomic<int> firstCalls( 0 );
	std::atomic<int> secondCalls( 0 );
	scheduler.schedule( "file:///c.urn", [ &firstCalls ]( uint64_t ) { firstCalls++; }, slowDebounce );
	scheduler.schedule( "file:///d.urn", [ &secondCalls ]( uint64_t ) { secondCalls++; }, slowDebounce );
	scheduler.flush();
	EXPECT_EQ( firstCalls.load(), 1 );
	EXPECT_EQ( secondCalls.load(), 1 );
}
