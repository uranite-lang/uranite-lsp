//
// @author hxAri (hxari)
// @create 2026-11-24 00:00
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
// End-to-end LSP client simulation suite (blueprints/BLUEPRINT-LSP-E2E-TESTS.md).
// Every request is routed through raw framed JSON-RPC against Server::step();
// no QueryService method is ever called directly.
//

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <fmt/format.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>

#include "uranite-lsp/server/server.hpp"

#ifndef URANITE_TEST_STDLIBS
#define URANITE_TEST_STDLIBS ""
#endif

using namespace uranite::lsp;

namespace {

	//
	// Encoding oracle: implemented independently from text/position.cpp so the
	// suite never verifies the server against itself.
	//

	uint32_t utf16Length( const std::string& text ) {
		uint32_t units = 0;
		std::size_t i = 0;
		while( i < text.size() ) {
			const unsigned char c = static_cast<unsigned char>( text[ i ] );
			if( c < 0x80 ) { i += 1; units += 1; }
			else if( ( c & 0xE0 ) == 0xC0 ) { i += 2; units += 1; }
			else if( ( c & 0xF0 ) == 0xE0 ) { i += 3; units += 1; }
			else if( ( c & 0xF8 ) == 0xF0 ) { i += 4; units += 2; }
			else { i += 1; units += 1; }
		}
		return units;
	}

	uint32_t utf16ToByte( const std::string& text, uint32_t units ) {
		uint32_t seen = 0;
		std::size_t i = 0;
		while( i < text.size() && seen < units ) {
			const unsigned char c = static_cast<unsigned char>( text[ i ] );
			if( c < 0x80 ) { i += 1; seen += 1; }
			else if( ( c & 0xE0 ) == 0xC0 ) { i += 2; seen += 1; }
			else if( ( c & 0xF0 ) == 0xE0 ) { i += 3; seen += 1; }
			else if( ( c & 0xF8 ) == 0xF0 ) { i += 4; seen += 2; }
			else { i += 1; seen += 1; }
		}
		return static_cast<uint32_t>( std::min<std::size_t>( i, text.size() ) );
	}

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

	std::string trimCopy( const std::string& value ) {
		const std::size_t first = value.find_first_not_of( " \t\r\n" );
		if( first == std::string::npos ) return "";
		const std::size_t last = value.find_last_not_of( " \t\r\n" );
		return value.substr( first, last - first + 1 );
	}

	std::string serializeJson( const llvm::json::Value& value ) {
		std::string result;
		llvm::raw_string_ostream stream( result );
		stream << value;
		stream.flush();
		return result;
	}

	//
	// Response views.
	//

	struct EditView {
		uint32_t startLine = 0;
		uint32_t startCol = 0;
		uint32_t endLine = 0;
		uint32_t endCol = 0;
		std::string newText;
	};

	struct CompletionItemView {
		std::string label;
		int kind = 0;
		std::string detail;
		std::string sortText;
		std::string documentation;
		bool hasData = false;
		std::string dataModule;
		std::string dataSymbol;
		bool hasAdditionalEdits = false;
		std::vector<EditView> edits;
		bool hasTextEdit = false;
		EditView textEdit;
		std::string rawJson;
	};

	struct CompletionResult {
		bool ok = false;
		std::vector<CompletionItemView> items;
	};

	struct DiagnosticView {
		std::string message;
		int severity = 0;
		uint32_t startLine = 0;
		uint32_t startCol = 0;
		uint32_t endLine = 0;
		uint32_t endCol = 0;
	};

	struct LocationView {
		bool valid = false;
		std::string uri;
		uint32_t startLine = 0;
		uint32_t startCol = 0;
		uint32_t endLine = 0;
		uint32_t endCol = 0;
	};

	struct HoverView {
		bool valid = false;
		std::string value;
	};

	struct SignatureResult {
		bool ok = false;
		bool valid = false;
		std::string label;
		int activeParameter = -1;
	};

	const CompletionItemView* findItem( const std::vector<CompletionItemView>& items, const std::string& label ) {
		for( const CompletionItemView& item : items ) {
			if( item.label == label ) return &item;
		}
		return nullptr;
	}

	bool hasItem( const std::vector<CompletionItemView>& items, const std::string& label ) {
		return findItem( items, label ) != nullptr;
	}

	//
	// Temporary multi-file workspace with real files, a manifest and a /self symlink.
	//

	class TempWorkspace {
		public:
			~TempWorkspace() {
				if( this->rootDirectory.empty() == false ) {
					std::error_code error;
					std::filesystem::remove_all( this->rootDirectory, error );
				}
			}

			void make( const std::string& manifest, const std::string& geometry, const std::string& render,
			           const std::string& main, const std::string& emoji, const std::string& generic,
			           const std::string& handler ) {
				const std::string parent = "/tmp/uranite-e2e";
				std::error_code error;
				std::filesystem::create_directories( parent, error );
				std::string pattern = parent + "/ws-XXXXXX";
				std::vector<char> buffer( pattern.begin(), pattern.end() );
				buffer.push_back( '\0' );
				const char* created = ::mkdtemp( buffer.data() );
				if( created == nullptr ) return;
				this->rootDirectory = created;
				this->writeFile( "uranite.yaml", manifest );
				this->writeFile( "src/mypkg/geometry.urn", geometry );
				this->writeFile( "src/mypkg/services/render.urn", render );
				this->writeFile( "src/mypkg/main.urn", main );
				this->writeFile( "src/mypkg/emoji.urn", emoji );
				this->writeFile( "src/mypkg/generic.urn", generic );
				this->writeFile( "src/mypkg/services/handler/Handler.urn", handler );
				std::filesystem::create_directory_symlink( ".", this->path( "self" ), error );
			}

			const std::string& root() const { return this->rootDirectory; }

			std::string path( const std::string& relative ) const {
				return this->rootDirectory + "/" + relative;
			}

			std::string uri( const std::string& relative ) const {
				return "file://" + this->path( relative );
			}

		private:
			void writeFile( const std::string& relative, const std::string& content ) {
				if( this->rootDirectory.empty() ) return;
				const std::filesystem::path target = std::filesystem::path( this->rootDirectory ) / relative;
				std::error_code error;
				std::filesystem::create_directories( target.parent_path(), error );
				std::ofstream file( target );
				if( file.is_open() == false ) return;
				file << content;
			}

			std::string rootDirectory;
	};

	//
	// Editor simulator: owns document buffers like a real client, converts
	// positions with its own encoding counters, and never bypasses JSON-RPC.
	//

	class LspTestClient {
		public:
			enum class Profile { VsCode, Neovim };

			struct ClientEdit {
				uint32_t startLine = 0;
				uint32_t startCol = 0;
				uint32_t endLine = 0;
				uint32_t endCol = 0;
				std::string newText;
			};

			LspTestClient( Profile profile, const std::string& workspaceRoot, bool configureTestStdlib = true )
				: profile( profile ), root( workspaceRoot ) {
				if( configureTestStdlib ) ::setenv( "URANITE_MODULES_PATH", URANITE_TEST_STDLIBS, 1 );
				this->input = std::tmpfile();
				this->output = std::tmpfile();
				this->server = std::make_unique<server::Server>( this->input, this->output );
			}

			~LspTestClient() {
				this->server.reset();
				if( this->output != nullptr ) std::fclose( this->output );
				if( this->input != nullptr ) std::fclose( this->input );
			}

			// --- lifecycle ---

			llvm::json::Object start() {
				const std::string params = this->initializeParams( this->root );
				this->request( this->nextId, "initialize", params );
				this->step();
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				llvm::json::Object result;
				if( message.has_value() ) {
					const llvm::json::Object* object = message->getAsObject();
					if( object != nullptr ) {
						if( const llvm::json::Object* payload = object->getObject( "result" ) ) result = *payload;
					}
				}
				const llvm::json::Object* capabilities = result.getObject( "capabilities" );
				if( capabilities != nullptr ) {
					this->negotiated = capabilities->getString( "positionEncoding" ).value_or( "utf-16" ).str();
					const llvm::json::Object* sync = capabilities->getObject( "textDocumentSync" );
					this->syncChange = static_cast<int>( sync->getInteger( "change" ).value_or( 1 ) );
				}
				this->notify( "initialized", "{}" );
				this->step();
				return result;
			}

			void shutdown() {
				this->request( this->nextId, "shutdown", "{}" );
				this->step();
				this->response( this->nextId++ );
			}

			bool exit() {
				this->appendFrame( R"({"jsonrpc":"2.0","method":"exit"})" );
				if( this->stepped == false ) {
					std::rewind( this->input );
					this->stepped = true;
				}
				return this->server->step();
			}

			// --- document model (the client owns its buffers) ---

			void open( const std::string& uri, const std::string& text ) {
				this->buffers[ uri ] = Buffer{ text, 1 };
				this->notify( "textDocument/didOpen", fmt::format(
					R"({{"textDocument":{{"uri":"{}","languageId":"uranite","version":1,"text":"{}"}}}})",
					uri, jsonEscape( text ) ) );
				this->step();
			}

			void change( const std::string& uri, const std::string& text ) {
				Buffer& buffer = this->buffers[ uri ];
				buffer.text = text;
				buffer.version++;
				this->notify( "textDocument/didChange", this->changeParams( uri, buffer.version, {
					fmt::format( R"({{"text":"{}"}})", jsonEscape( text ) ) } ) );
				this->step();
			}

			void applyEdits( const std::string& uri, const std::vector<ClientEdit>& edits ) {
				Buffer& buffer = this->buffers[ uri ];
				std::vector<std::string> events;
				for( const ClientEdit& edit : edits ) {
					events.push_back( this->rangeChangeEvent( buffer.text, edit ) );
					this->spliceBuffer( buffer.text, edit );
				}
				buffer.version++;
				if( this->syncChange == 2 ) {
					this->notify( "textDocument/didChange", this->changeParams( uri, buffer.version, events ) );
				}
				else {
					this->notify( "textDocument/didChange", this->changeParams( uri, buffer.version, {
						fmt::format( R"({{"text":"{}"}})", jsonEscape( buffer.text ) ) } ) );
				}
				this->step();
			}

			std::vector<ClientEdit> completionEdits( const CompletionItemView& item ) const {
				std::vector<ClientEdit> edits;
				if( item.hasTextEdit ) {
					edits.push_back( { item.textEdit.startLine, item.textEdit.startCol,
						item.textEdit.endLine, item.textEdit.endCol, item.textEdit.newText } );
				}
				for( const EditView& edit : item.edits ) {
					edits.push_back( { edit.startLine, edit.startCol, edit.endLine, edit.endCol, edit.newText } );
				}
				return edits;
			}

			void applyCompletionEdits( const std::string& uri, const CompletionItemView& item ) {
				this->applyEdits( uri, this->completionEdits( item ) );
			}

			void typeAt( const std::string& uri, uint32_t line, uint32_t character, const std::string& keystrokes ) {
				this->applyEdits( uri, { ClientEdit{ line, character, line, character, keystrokes } } );
			}

			void rawChange( const std::string& uri, int version, const std::string& contentChangesJson ) {
				this->notify( "textDocument/didChange", fmt::format(
					R"({{"textDocument":{{"uri":"{}","version":{}}},"contentChanges":[{}]}})",
					uri, version, contentChangesJson ) );
				this->step();
			}

			/** @brief Mirrors an edit into the client-side buffer without notifying the server. */
			void spliceLocally( const std::string& uri, const ClientEdit& edit ) {
				this->spliceBuffer( this->buffers[ uri ].text, edit );
				this->buffers[ uri ].version++;
			}

			void close( const std::string& uri ) {
				this->buffers.erase( uri );
				this->notify( "textDocument/didClose", fmt::format(
					R"({{"textDocument":{{"uri":"{}"}}}})", uri ) );
				this->step();
			}

			const std::string& buffer( const std::string& uri ) {
				return this->buffers[ uri ].text;
			}

			// --- feature requests ---

			CompletionResult completion( const std::string& uri, uint32_t line, uint32_t character ) {
				const int id = this->request( this->nextId++, "textDocument/completion",
					this->positionParams( uri, line, character ) );
				this->step();
				return this->completionAt( id );
			}

			llvm::json::Object resolve( const CompletionItemView& item ) {
				llvm::json::Object empty;
				this->request( this->nextId, "completionItem/resolve", item.rawJson );
				this->step();
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				if( message.has_value() == false ) return empty;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return empty;
				if( const llvm::json::Object* result = object->getObject( "result" ) ) return *result;
				return empty;
			}

			HoverView hover( const std::string& uri, uint32_t line, uint32_t character ) {
				this->request( this->nextId, "textDocument/hover", this->positionParams( uri, line, character ) );
				this->step();
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				HoverView view;
				if( message.has_value() == false ) return view;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return view;
				const llvm::json::Value* result = object->get( "result" );
				if( result == nullptr ) return view;
				const llvm::json::Object* payload = result->getAsObject();
				if( payload == nullptr ) return view;
				const llvm::json::Object* contents = payload->getObject( "contents" );
				if( contents == nullptr ) return view;
				const auto value = contents->getString( "value" );
				if( value.has_value() == false ) return view;
				view.value = value->str();
				view.valid = true;
				return view;
			}

			LocationView definition( const std::string& uri, uint32_t line, uint32_t character ) {
				this->request( this->nextId, "textDocument/definition", this->positionParams( uri, line, character ) );
				this->step();
				return this->locationResponse( this->response( this->nextId++ ) );
			}

			std::FILE* outputFileForDebug() const { return this->output; }

			// --- diagnostics (drained from pending notifications) ---
			std::vector<DiagnosticView> diagnostics( const std::string& uri ) {
				// Drain all pending frames, capturing publishDiagnostics.
				while( true ) {
					std::size_t saved = this->outputOffset;
					auto body = this->readFrameBody( this->outputOffset );
					if( body.has_value() == false ) { this->outputOffset = saved; break; }
					auto parsed = llvm::json::parse( *body );
					if( !parsed ) continue;
					const llvm::json::Object* object = parsed->getAsObject();
					if( object == nullptr ) continue;
					const auto method = object->getString( "method" );
					if( method.has_value() == false || method->str() != "textDocument/publishDiagnostics" ) continue;
					const llvm::json::Object* params = object->getObject( "params" );
					if( params == nullptr ) continue;
					const auto uriValue = params->getString( "uri" );
					if( uriValue.has_value() == false ) continue;
					const llvm::json::Array* diags = params->getArray( "diagnostics" );
					std::vector<DiagnosticView> views;
					if( diags != nullptr ) {
						for( const llvm::json::Value& d : *diags ) {
							const llvm::json::Object* dobj = d.getAsObject();
							if( dobj == nullptr ) continue;
							DiagnosticView view;
							view.message = dobj->getString( "message" ).value_or( "" ).str();
							view.severity = static_cast<int>( dobj->getInteger( "severity" ).value_or( 0 ) );
							const llvm::json::Object* range = dobj->getObject( "range" );
							const llvm::json::Object* start = range == nullptr ? nullptr : range->getObject( "start" );
							const llvm::json::Object* end = range == nullptr ? nullptr : range->getObject( "end" );
							view.startLine = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "line" ).value_or( 0 ) );
							view.startCol = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "character" ).value_or( 0 ) );
							view.endLine = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "line" ).value_or( 0 ) );
							view.endCol = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "character" ).value_or( 0 ) );
							views.push_back( std::move( view ) );
						}
					}
					// Cache every drained publish so a later lookup for a
					// different URI still sees diagnostics that arrived while
					// querying another document.
					this->lastDiagnostics[ uriValue->str() ] = std::move( views );
				}
				auto it = this->lastDiagnostics.find( uri );
				if( it == this->lastDiagnostics.end() ) return {};
				return it->second;
			}

			std::vector<LocationView> references( const std::string& uri, uint32_t line, uint32_t character,
			                                       bool includeDeclaration ) {
				const std::string params = fmt::format(
					R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"context":{{"includeDeclaration":{}}}}})",
					uri, line, character, includeDeclaration ? "true" : "false" );
				this->request( this->nextId, "textDocument/references", params );
				this->step();
				std::vector<LocationView> locations;
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				if( message.has_value() == false ) return locations;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return locations;
				const llvm::json::Value* payload = object->get( "result" );
				if( payload == nullptr || payload->getAsArray() == nullptr ) return locations;
				for( const llvm::json::Value& value : *payload->getAsArray() ) {
					const llvm::json::Object* entry = value.getAsObject();
					if( entry == nullptr ) continue;
					const auto uriValue = entry->getString( "uri" );
					if( uriValue.has_value() == false ) continue;
					const llvm::json::Object* range = entry->getObject( "range" );
					const llvm::json::Object* start = range == nullptr ? nullptr : range->getObject( "start" );
					const llvm::json::Object* end = range == nullptr ? nullptr : range->getObject( "end" );
					LocationView view;
					view.uri = uriValue->str();
					view.startLine = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "line" ).value_or( 0 ) );
					view.startCol = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "character" ).value_or( 0 ) );
					view.endLine = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "line" ).value_or( 0 ) );
					view.endCol = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "character" ).value_or( 0 ) );
					view.valid = true;
					locations.push_back( std::move( view ) );
				}
				return locations;
			}

			/** @brief textDocument/rename returning the raw changes object. */
			llvm::json::Object rename( const std::string& uri, uint32_t line, uint32_t character,
			                           const std::string& newName ) {
				const std::string params = fmt::format(
					R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}},"newName":"{}"}})",
					uri, line, character, newName );
				this->request( this->nextId, "textDocument/rename", params );
				this->step();
				llvm::json::Object empty;
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				if( message.has_value() == false ) return empty;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return empty;
				const llvm::json::Object* result = object->getObject( "result" );
				if( result == nullptr ) return empty;
				const llvm::json::Object* changes = result->getObject( "changes" );
				if( changes == nullptr ) return empty;
				return *changes;
			}

			SignatureResult signatureHelp( const std::string& uri, uint32_t line, uint32_t character ) {
				this->request( this->nextId, "textDocument/signatureHelp", this->positionParams( uri, line, character ) );
				this->step();
				SignatureResult result;
				const std::optional<llvm::json::Value> message = this->response( this->nextId++ );
				if( message.has_value() == false ) return result;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return result;
				result.ok = object->get( "result" ) != nullptr || object->get( "error" ) != nullptr;
				const llvm::json::Value* payload = object->get( "result" );
				if( payload == nullptr || payload->getAsObject() == nullptr ) return result;
				const llvm::json::Object* help = payload->getAsObject();
				const llvm::json::Array* signatures = help->getArray( "signatures" );
				if( signatures == nullptr || signatures->empty() ) return result;
				const llvm::json::Object* signature = ( *signatures )[ 0 ].getAsObject();
				if( signature == nullptr ) return result;
				const auto label = signature->getString( "label" );
				if( label.has_value() == false ) return result;
				result.label = label->str();
				result.activeParameter = static_cast<int>( help->getInteger( "activeParameter" ).value_or( -1 ) );
				result.valid = true;
				return result;
			}

			// --- low-level access for lifecycle and resilience tests ---

			int request( const std::string& method, const std::string& params ) {
				return this->request( this->nextId++, method, params );
			}

			int request( int id, const std::string& method, const std::string& params ) {
				this->appendFrame( fmt::format(
					R"({{"jsonrpc":"2.0","id":{},"method":"{}","params":{}}})", id, method, params ) );
				return id;
			}

			void sendNotification( const std::string& method, const std::string& params ) {
				this->notify( method, params );
			}

			void sendRaw( const std::string& frame ) {
				this->appendFrame( frame );
			}

			/** @brief Writes raw unframed bytes into the input stream (malformed-frame tests). */
			void sendBytes( const std::string& bytes ) {
				const long readPosition = std::ftell( this->input );
				std::fseek( this->input, 0, SEEK_END );
				std::fwrite( bytes.data(), 1, bytes.size(), this->input );
				std::fflush( this->input );
				std::fseek( this->input, readPosition, SEEK_SET );
			}

			void stepOnce() {
				this->step();
			}

			std::optional<llvm::json::Value> takeResponse( int id ) {
				return this->response( id );
			}

			int rawId() { return this->nextId++; }

			// --- oracle ---

			std::pair<uint32_t, uint32_t> posOf( const std::string& uri, const std::string& needle,
			                                     uint32_t offsetInNeedle = 0 ) {
				const std::string& text = this->buffers[ uri ].text;
				const std::size_t found = text.find( needle );
				if( found == std::string::npos ) return std::make_pair( 0, 0 );
				const std::size_t byteOffset = found + offsetInNeedle;
				uint32_t line = 0;
				std::size_t lineStart = 0;
				for( std::size_t i = 0; i < byteOffset; i++ ) {
					if( text[ i ] == '\n' ) {
						line++;
						lineStart = i + 1;
					}
				}
				const std::string prefix = text.substr( lineStart, byteOffset - lineStart );
				const uint32_t character = this->negotiated == "utf-8"
					? static_cast<uint32_t>( prefix.size() )
					: utf16Length( prefix );
				return std::make_pair( line, character );
			}

			std::pair<uint32_t, uint32_t> posAfter( const std::string& uri, const std::string& needle ) {
				return this->posOf( uri, needle, static_cast<uint32_t>( needle.size() ) );
			}

			const std::string& encoding() const { return this->negotiated; }
			int changeKind() const { return this->syncChange; }

		private:
			struct Buffer {
				std::string text;
				int version = 1;
			};

			std::string initializeParams( const std::string& workspaceRoot ) {
				const std::string rootUri = "file://" + workspaceRoot;
				if( this->profile == Profile::VsCode ) {
					return fmt::format(
						R"({{"processId":null,"rootUri":"{}","workspaceFolders":[{{"uri":"{}","name":"e2e"}}],)"
						R"("capabilities":{{"general":{{"positionEncodings":["utf-16"]}},)"
						R"("textDocument":{{"completion":{{"snippetSupport":true,)"
						R"("resolveSupport":{{"properties":["documentation","additionalTextEdits"]}}}}}},)"
						R"("workspace":{{"workspaceFolders":true}}}},)"
						R"("initializationOptions":{{"modulesPath":"{}"}}}})",
						rootUri, rootUri, URANITE_TEST_STDLIBS );
				}
				return fmt::format(
					R"({{"processId":null,"rootUri":"{}","capabilities":{{"general":{{"positionEncodings":["utf-8"]}},)"
					R"("textDocument":{{"synchronization":{{"dynamicRegistration":false,"didSave":true}}}}}}}})",
					rootUri );
			}

			void notify( const std::string& method, const std::string& params ) {
				this->appendFrame( fmt::format(
					R"({{"jsonrpc":"2.0","method":"{}","params":{}}})", method, params ) );
			}

			void appendFrame( const std::string& body ) {
				const long readPosition = std::ftell( this->input );
				std::fseek( this->input, 0, SEEK_END );
				const std::string header = fmt::format( "Content-Length: {}\r\n\r\n", body.size() );
				std::fwrite( header.data(), 1, header.size(), this->input );
				std::fwrite( body.data(), 1, body.size(), this->input );
				std::fflush( this->input );
				std::fseek( this->input, readPosition, SEEK_SET );
			}

			void step() {
				if( this->stepped == false ) {
					std::rewind( this->input );
					this->stepped = true;
				}
				EXPECT_TRUE( this->server->step() );
			}

			std::optional<std::string> readFrameBody( std::size_t& offset ) {
				std::fseek( this->output, static_cast<long>( offset ), SEEK_SET );
				char line[ 4096 ];
				bool sawBlank = false;
				while( std::fgets( line, sizeof( line ), this->output ) != nullptr ) {
					if( std::strcmp( line, "\r\n" ) == 0 || std::strcmp( line, "\n" ) == 0 ) {
						sawBlank = true;
						break;
					}
				}
				if( sawBlank == false ) return std::nullopt;

				std::fseek( this->output, static_cast<long>( offset ), SEEK_SET );
				std::string headers;
				while( std::fgets( line, sizeof( line ), this->output ) != nullptr ) {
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
					const std::size_t read = std::fread( body.data(), 1, body.size(), this->output );
					if( read != body.size() ) return std::nullopt;
				}
				offset = static_cast<std::size_t>( std::ftell( this->output ) );
				return body;
			}

			std::optional<llvm::json::Value> response( int id ) {
				for( int attempt = 0; attempt < 256; attempt++ ) {
					const std::optional<std::string> body = this->readFrameBody( this->outputOffset );
					if( body.has_value() == false ) return std::nullopt;
					llvm::Expected<llvm::json::Value> parsed = llvm::json::parse( *body );
					if( !parsed ) continue;
					const llvm::json::Object* object = parsed->getAsObject();
					if( object == nullptr ) continue;
					const auto method = object->getString( "method" );
					if( method.has_value() && method->str() == "textDocument/publishDiagnostics" ) {
						const llvm::json::Object* params = object->getObject( "params" );
						if( params != nullptr ) {
							const auto uriValue = params->getString( "uri" );
							if( uriValue.has_value() ) {
								const llvm::json::Array* diags = params->getArray( "diagnostics" );
								std::vector<DiagnosticView> views;
								if( diags != nullptr ) {
									for( const llvm::json::Value& d : *diags ) {
										const llvm::json::Object* dobj = d.getAsObject();
										if( dobj == nullptr ) continue;
										DiagnosticView view;
										view.message = dobj->getString( "message" ).value_or( "" ).str();
										view.severity = static_cast<int>( dobj->getInteger( "severity" ).value_or( 0 ) );
										const llvm::json::Object* range = dobj->getObject( "range" );
										const llvm::json::Object* start = range == nullptr ? nullptr : range->getObject( "start" );
										const llvm::json::Object* end = range == nullptr ? nullptr : range->getObject( "end" );
										view.startLine = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "line" ).value_or( 0 ) );
										view.startCol = static_cast<uint32_t>( start == nullptr ? 0 : start->getInteger( "character" ).value_or( 0 ) );
										view.endLine = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "line" ).value_or( 0 ) );
										view.endCol = static_cast<uint32_t>( end == nullptr ? 0 : end->getInteger( "character" ).value_or( 0 ) );
										views.push_back( std::move( view ) );
									}
								}
								this->lastDiagnostics[ uriValue->str() ] = views;
							}
						}
						continue;
					}
					const std::optional<int64_t> messageId = object->getInteger( "id" );
					if( messageId.has_value() == false || *messageId != id ) continue;
					return *parsed;
				}
				return std::nullopt;
			}

			std::string positionParams( const std::string& uri, uint32_t line, uint32_t character ) {
				return fmt::format(
					R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":{},"character":{}}}}})",
					uri, line, character );
			}

			std::string changeParams( const std::string& uri, int version, const std::vector<std::string>& events ) {
				std::string joined;
				for( std::size_t i = 0; i < events.size(); i++ ) {
					if( i > 0 ) joined += ",";
					joined += events[ i ];
				}
				return fmt::format(
					R"({{"textDocument":{{"uri":"{}","version":{}}},"contentChanges":[{}]}})",
					uri, version, joined );
			}

			std::string rangeChangeEvent( const std::string& text, const ClientEdit& edit ) {
				const std::string start = this->rangePoint( text, edit.startLine, edit.startCol );
				const std::string end = this->rangePoint( text, edit.endLine, edit.endCol );
				return fmt::format(
					R"({{"range":{{"start":{},"end":{}}},"text":"{}"}})", start, end, jsonEscape( edit.newText ) );
			}

			std::string rangePoint( const std::string& /*text*/, uint32_t line, uint32_t character ) {
				// ClientEdit coordinates are already LSP positions in the negotiated encoding.
				return fmt::format( R"({{"line":{},"character":{}}})", line, character );
			}

			std::size_t columnToByte( const std::string& lineText, uint32_t character ) {
				if( this->negotiated == "utf-8" ) return std::min<std::size_t>( character, lineText.size() );
				return utf16ToByte( lineText, character );
			}

			void spliceBuffer( std::string& text, const ClientEdit& edit ) {
				std::size_t lineStart = 0;
				uint32_t current = 0;
				while( current < edit.startLine ) {
					const std::size_t newline = text.find( '\n', lineStart );
					if( newline == std::string::npos ) break;
					lineStart = newline + 1;
					current++;
				}
				std::size_t startLineEnd = text.find( '\n', lineStart );
				if( startLineEnd == std::string::npos ) startLineEnd = text.size();
				const std::string startLineText = text.substr( lineStart, startLineEnd - lineStart );
				const std::size_t startOffset = lineStart + columnToByte( startLineText, edit.startCol );

				std::size_t endLineStart = lineStart;
				uint32_t endCurrent = edit.startLine;
				while( endCurrent < edit.endLine ) {
					const std::size_t newline = text.find( '\n', endLineStart );
					if( newline == std::string::npos ) break;
					endLineStart = newline + 1;
					endCurrent++;
				}
				std::size_t endLineEnd = text.find( '\n', endLineStart );
				if( endLineEnd == std::string::npos ) endLineEnd = text.size();
				const std::string endLineText = text.substr( endLineStart, endLineEnd - endLineStart );
				const std::size_t endOffset = endLineStart + columnToByte( endLineText, edit.endCol );

				if( startOffset > endOffset || startOffset > text.size() ) return;
				text = text.substr( 0, startOffset ) + edit.newText + text.substr( std::min( endOffset, text.size() ) );
			}

			CompletionResult completionAt( int id ) {
				CompletionResult result;
				const std::optional<llvm::json::Value> message = this->response( id );
				if( message.has_value() == false ) return result;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return result;
				const llvm::json::Value* payload = object->get( "result" );
				if( payload == nullptr || payload->getAsArray() == nullptr ) return result;
				result.ok = true;
				for( const llvm::json::Value& value : *payload->getAsArray() ) {
					const llvm::json::Object* item = value.getAsObject();
					if( item == nullptr ) continue;
					CompletionItemView view;
					view.rawJson = serializeJson( value );
					auto parseEdit = []( const llvm::json::Object* editObject ) {
						EditView edit;
						if( editObject == nullptr ) return edit;
						const llvm::json::Object* range = editObject->getObject( "range" );
						if( range != nullptr ) {
							const llvm::json::Object* start = range->getObject( "start" );
							const llvm::json::Object* end = range->getObject( "end" );
							if( start != nullptr ) {
								edit.startLine = static_cast<uint32_t>( start->getInteger( "line" ).value_or( 0 ) );
								edit.startCol = static_cast<uint32_t>( start->getInteger( "character" ).value_or( 0 ) );
							}
							if( end != nullptr ) {
								edit.endLine = static_cast<uint32_t>( end->getInteger( "line" ).value_or( 0 ) );
								edit.endCol = static_cast<uint32_t>( end->getInteger( "character" ).value_or( 0 ) );
							}
						}
						if( const auto newText = editObject->getString( "newText" ) ) edit.newText = newText->str();
						return edit;
					};
					if( const llvm::json::Object* textEdit = item->getObject( "textEdit" ) ) {
						view.hasTextEdit = true;
						view.textEdit = parseEdit( textEdit );
					}
					if( const auto label = item->getString( "label" ) ) view.label = label->str();
					view.kind = static_cast<int>( item->getInteger( "kind" ).value_or( 0 ) );
					if( const auto detail = item->getString( "detail" ) ) view.detail = detail->str();
					if( const auto sortText = item->getString( "sortText" ) ) view.sortText = sortText->str();
					if( const auto documentation = item->getString( "documentation" ) ) view.documentation = documentation->str();
					const llvm::json::Object* data = item->getObject( "data" );
					if( data != nullptr ) {
						view.hasData = true;
						if( const auto module = data->getString( "module" ) ) view.dataModule = module->str();
						if( const auto symbol = data->getString( "symbol" ) ) view.dataSymbol = symbol->str();
					}
					const llvm::json::Array* edits = item->getArray( "additionalTextEdits" );
					if( edits != nullptr && edits->empty() == false ) {
						view.hasAdditionalEdits = true;
						for( const llvm::json::Value& editValue : *edits ) {
							const llvm::json::Object* editObject = editValue.getAsObject();
							if( editObject == nullptr ) continue;
							EditView edit;
							const llvm::json::Object* range = editObject->getObject( "range" );
							if( range != nullptr ) {
								const llvm::json::Object* start = range->getObject( "start" );
								const llvm::json::Object* end = range->getObject( "end" );
								if( start != nullptr ) {
									edit.startLine = static_cast<uint32_t>( start->getInteger( "line" ).value_or( 0 ) );
									edit.startCol = static_cast<uint32_t>( start->getInteger( "character" ).value_or( 0 ) );
								}
								if( end != nullptr ) {
									edit.endLine = static_cast<uint32_t>( end->getInteger( "line" ).value_or( 0 ) );
									edit.endCol = static_cast<uint32_t>( end->getInteger( "character" ).value_or( 0 ) );
								}
							}
							if( const auto newText = editObject->getString( "newText" ) ) edit.newText = newText->str();
							view.edits.push_back( edit );
						}
					}
					result.items.push_back( std::move( view ) );
				}
				return result;
			}

			LocationView locationResponse( const std::optional<llvm::json::Value>& message ) {
				LocationView view;
				if( message.has_value() == false ) return view;
				const llvm::json::Object* object = message->getAsObject();
				if( object == nullptr ) return view;
				const llvm::json::Value* payload = object->get( "result" );
				if( payload == nullptr || payload->getAsObject() == nullptr ) return view;
				const llvm::json::Object* location = payload->getAsObject();
				const auto uri = location->getString( "uri" );
				if( uri.has_value() == false ) return view;
				view.uri = uri->str();
				const llvm::json::Object* range = location->getObject( "range" );
				if( range == nullptr ) return view;
				const llvm::json::Object* start = range->getObject( "start" );
				const llvm::json::Object* end = range->getObject( "end" );
				if( start == nullptr || end == nullptr ) return view;
				view.startLine = static_cast<uint32_t>( start->getInteger( "line" ).value_or( 0 ) );
				view.startCol = static_cast<uint32_t>( start->getInteger( "character" ).value_or( 0 ) );
				view.endLine = static_cast<uint32_t>( end->getInteger( "line" ).value_or( 0 ) );
				view.endCol = static_cast<uint32_t>( end->getInteger( "character" ).value_or( 0 ) );
				view.valid = true;
				return view;
			}

			Profile profile;
			std::string root;
			std::FILE* input = nullptr;
			std::FILE* output = nullptr;
			bool stepped = false;
			std::size_t outputOffset = 0;
			std::string negotiated = "utf-16";
			int syncChange = 1;
			int nextId = 1;
			std::unique_ptr<server::Server> server;
			std::map<std::string, Buffer> buffers;
			std::map<std::string, std::vector<DiagnosticView>> lastDiagnostics;
	};

	//
	// Fixture sources: verified against uranite-tsitter/grammar.js and stdlibs/*.urn.
	//

	const char* const manifestSource =
		"package:\n"
		"    entry: src/mypkg/main.urn\n"
		"build:\n"
		"    include-paths: [ src ]\n";

	const char* const geometrySource = R"URN(package mypkg.geometry

from uranite.language.string import String

public type Scalar = I64

public const I64 MAX_POINTS = 64

"""
Color palette used by the demo workspace.
"""
public enum Color:
	unit RED
	unit GREEN
	unit BLUE

public struct Point:
	public I64 x
	public I64 y

"""
Anything that can draw itself onto a surface.
"""
public interface Drawable:
	public function draw( self ) -> Void

public trait Scalable:
	public function scale( self, I64 factor ) -> Void

"""
Base shape carrying an origin, a nominal area and hooks.
"""
public abstract class Shape implements Drawable:

	"""
	Shapes have a position and a nominal area in units.
	"""

	public Point origin
	protect I64 area = 0
	private I64 hidden = 1

	public function Shape( self, Point origin ):
		self.origin = origin

	public naked function raw( self, I64 value ) -> I64:
		return value

	public native function intrinsic( self ) -> Void:
		pass

	public virtual function describe( self ) -> String:
		return "shape"

	public function draw( self ) -> Void:
		pass

"""
Circle with a radius that scales by a factor.
"""
public class Circle extends Shape implements Scalable:

	"""
	A circle is a shape with a positive radius.
	"""

	public I64 radius = 1

	public function Circle( self, Point origin, I64 radius ):
		parent( origin )
		self.radius = radius

	public override function describe( self ) -> String:
		return "circle"

	public function scale( self, I64 factor ) -> Void:
		self.radius = self.radius * factor

public function distance( Point a, Point b ) -> I64:

	"""
	Squared distance between two points.
	"""

	I64 dx = a.x - b.x
	I64 dy = a.y - b.y
	I64 total = dx * dx + dy * dy
	if total > 0:
		I64 adjusted = total * 2
		total = adjusted
	return total

public function makeColor() -> Color:
	return Color.RED)URN";

	const char* const renderSource = R"URN(package mypkg.services.render

from uranite.language.boolean import Boolean
from uranite.memory.memory import Memory
from mypkg.geometry import Circle, Point, Shape

extern function sysCall( I64 number ) -> I64

public function poke( I64 value ) -> I64:
	unsafe:
		I64 stored = value
		return stored

public function asmProbe( I64 input ) -> I64:
	asm volatile:
		x86-64 "movq $1, %0" : output( "=r" input ) : input( "r" input ) : clobber( "memory" )
		aarch64 "mov x0, x0" : output( "=r" input ) : input( "r" input ) : clobber( "memory" )
	return input

public async function sweep( Memory<I64> buffer ) -> Void:
	defer sysCall( 1 )
	defer:
		pass
	try:
		I64 first = buffer[ 0 ]
	except as e:
		raise e
	finally:
		pass

public function classify( Circle c, Shape s ) -> Boolean:
	I64 probe = 0
	if c instanceof Circle:
		probe = 1
	if s subclassof Shape:
		probe = 2
	I64 cell = addressof probe
	I64 moved = move cell
	return True)URN";

	const char* const mainSource = R"URN(package mypkg

from mypkg.geometry import Circle, Point, distance

"""
Entry point of the demo workspace used by the e2e suite.
"""
public function getUser() -> Circle:
	return new Circle( new Point( 1, 2 ), 3 )

public function main() -> I32:
	Circle user = getUser()
	I64 px = user.origin.x
	I64 py = user.origin.y
	I64 gap = distance( user.origin, new Point( 5, 5 ) )
	return 0)URN";

	const char* const handlerSource = R"URN(package mypkg.services.handler

"""
Capitalized file-layout module used by resolution tests.
"""
public class Handler:
	public I64 handle = 0)URN";

	const char* const genericSource = R"URN(package mypkg.generic

"""
Generic containers used by nested type completion cases.
"""
public class Box<T>:
	public T inner

public class Pair<A, B>:
	public A first
	public B second)URN";

	const char* const emojiSource = R"URN(package mypkg.emoji

from uranite.language.string import String

public function greet() -> String:
	String banner = "🚀🇮🇩日本語"
	String joined = "🚀" + banner
	return joined)URN";

	//
	// GTest fixture.
	//

	class LspClientE2e : public ::testing::Test {
		protected:
			void SetUp() override {
				this->workspace.make( manifestSource, geometrySource, renderSource, mainSource, emojiSource,
					genericSource, handlerSource );
				ASSERT_FALSE( this->workspace.root().empty() );
			}

			std::unique_ptr<LspTestClient> vscode() {
				auto client = std::make_unique<LspTestClient>( LspTestClient::Profile::VsCode, this->workspace.root() );
				client->start();
				return client;
			}

			std::unique_ptr<LspTestClient> neovim() {
				auto client = std::make_unique<LspTestClient>( LspTestClient::Profile::Neovim, this->workspace.root() );
				client->start();
				return client;
			}

			std::unique_ptr<LspTestClient> neovimDefaultStdlib() {
				const char* previousValue = std::getenv( "URANITE_MODULES_PATH" );
				std::optional<std::string> previous;
				if( previousValue != nullptr ) previous = previousValue;
				::unsetenv( "URANITE_MODULES_PATH" );
				auto client = std::make_unique<LspTestClient>( LspTestClient::Profile::Neovim, this->workspace.root(), false );
				client->start();
				if( previous.has_value() ) ::setenv( "URANITE_MODULES_PATH", previous->c_str(), 1 );
				else ::unsetenv( "URANITE_MODULES_PATH" );
				return client;
			}

			TempWorkspace workspace;
	};

	// ---------------------------------------------------------------------------
	// Suite: LspClientLifecycle (blueprint section 1 - handshake and workspace)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, VsCodeProfileHandshakeAndCapabilities ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		ASSERT_EQ( client->encoding(), "utf-16" );

		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "getUser()" );
		const CompletionResult completion = client->completion( uri, position.first, position.second + 1 );
		ASSERT_TRUE( completion.ok );

		const HoverView hover = client->hover( uri, position.first, position.second + 1 );
		EXPECT_TRUE( hover.valid );

		client->shutdown();
		EXPECT_FALSE( client->exit() );
	}

	TEST_F( LspClientE2e, InitializeAdvertisesVsCodeRelevantCapabilities ) {
		LspTestClient client( LspTestClient::Profile::VsCode, this->workspace.root() );
		const llvm::json::Object result = client.start();
		const llvm::json::Object* capabilities = result.getObject( "capabilities" );
		ASSERT_NE( capabilities, nullptr );

		EXPECT_EQ( capabilities->getString( "positionEncoding" ).value_or( "" ).str(), "utf-16" );
		EXPECT_TRUE( capabilities->getBoolean( "hoverProvider" ).value_or( false ) );
		EXPECT_TRUE( capabilities->getBoolean( "definitionProvider" ).value_or( false ) );

		const llvm::json::Object* sync = capabilities->getObject( "textDocumentSync" );
		ASSERT_NE( sync, nullptr );
		EXPECT_TRUE( sync->getBoolean( "openClose" ).value_or( false ) );
		EXPECT_EQ( sync->getInteger( "change" ).value_or( 1 ), 2 );

		const llvm::json::Object* completion = capabilities->getObject( "completionProvider" );
		ASSERT_NE( completion, nullptr );
		EXPECT_TRUE( completion->getBoolean( "resolveProvider" ).value_or( false ) );
		const llvm::json::Array* triggers = completion->getArray( "triggerCharacters" );
		ASSERT_NE( triggers, nullptr );
		bool hasDot = false;
		bool hasColon = false;
		bool hasParen = false;
		for( const llvm::json::Value& trigger : *triggers ) {
			const auto text = trigger.getAsString();
			if( text.has_value() == false ) continue;
			if( text->str() == "." ) hasDot = true;
			if( text->str() == ":" ) hasColon = true;
			if( text->str() == "(" ) hasParen = true;
		}
		EXPECT_TRUE( hasDot );
		EXPECT_TRUE( hasColon );
		EXPECT_TRUE( hasParen );

		const llvm::json::Object* signature = capabilities->getObject( "signatureHelpProvider" );
		ASSERT_NE( signature, nullptr );
		EXPECT_NE( signature->getArray( "triggerCharacters" ), nullptr );
	}

	TEST_F( LspClientE2e, NeovimProfileNegotiatesUtf8AndIncrementalSync ) {
		std::unique_ptr<LspTestClient> client = this->neovim();
		ASSERT_EQ( client->encoding(), "utf-8" );
		ASSERT_EQ( client->changeKind(), 2 );

		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		// The harness honours the advertised sync kind and sends range events.
		const auto anchor = client->posAfter( uri, "new Point( 5, 5 ) )" );
		client->typeAt( uri, anchor.first, anchor.second, "\n\tI64 fresh = 4\n\tI64 pick = fresh" );

		const auto usage = client->posAfter( uri, "pick = " );
		const HoverView hover = client->hover( uri, usage.first, usage.second + 1 );
		EXPECT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "fresh" ), std::string::npos );
	}

	TEST_F( LspClientE2e, PreInitializeRequestsRejectedWithMinus32002 ) {
		LspTestClient client( LspTestClient::Profile::VsCode, this->workspace.root() );
		const int id = client.rawId();
		client.sendNotification( "textDocument/didOpen", fmt::format(
			R"({{"textDocument":{{"uri":"file:///tmp/uranite-e2e-preinit.urn","languageId":"uranite","version":1,"text":"package t\n"}}}})" ) );
		client.stepOnce();
		client.request( id, "textDocument/hover",
			R"({"textDocument":{"uri":"file:///tmp/uranite-e2e-preinit.urn"},"position":{"line":0,"character":0}})" );
		client.stepOnce();

		const std::optional<llvm::json::Value> message = client.takeResponse( id );
		ASSERT_TRUE( message.has_value() );
		const llvm::json::Object* object = message->getAsObject();
		ASSERT_NE( object, nullptr );
		const llvm::json::Object* error = object->getObject( "error" );
		ASSERT_NE( error, nullptr );
		EXPECT_EQ( error->getInteger( "code" ).value_or( 0 ), -32002 );
	}

	TEST_F( LspClientE2e, ShutdownThenExitTerminatesStepLoop ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const HoverView hover = client->hover( uri, client->posOf( uri, "getUser()" ).first,
			client->posOf( uri, "getUser()" ).second + 1 );
		EXPECT_TRUE( hover.valid );

		const int id = client->rawId();
		client->request( id, "shutdown", "{}" );
		client->stepOnce();
		const std::optional<llvm::json::Value> shutdownResponse = client->takeResponse( id );
		ASSERT_TRUE( shutdownResponse.has_value() );
		const llvm::json::Object* object = shutdownResponse->getAsObject();
		ASSERT_NE( object, nullptr );
		EXPECT_TRUE( object->get( "result" ) != nullptr );

		EXPECT_FALSE( client->exit() );
	}

	TEST_F( LspClientE2e, WorkspaceFoldersSetTheModuleGraphRoot ) {
		// G1: workspaceFolders[0].uri is honored even without rootUri.
		const std::string rootUri = "file://" + this->workspace.root();
		const std::string params = fmt::format(
			R"({{"processId":null,"rootUri":null,"workspaceFolders":[{{"uri":"{}","name":"e2e"}}],)"
			R"("capabilities":{{"general":{{"positionEncodings":["utf-16"]}}}},)"
			R"("initializationOptions":{{"modulesPath":"{}"}}}})",
			rootUri, URANITE_TEST_STDLIBS );
		LspTestClient client( LspTestClient::Profile::VsCode, this->workspace.root() );
		const int id = client.rawId();
		client.request( id, "initialize", params );
		client.stepOnce();
		const std::optional<llvm::json::Value> init = client.takeResponse( id );
		ASSERT_TRUE( init.has_value() );
		client.sendNotification( "initialized", "{}" );
		client.stepOnce();

		const std::string uri = "file:///tmp/uranite-e2e-folders.urn";
		const std::string source = "package e2e\n\nfrom mypkg.geometry import Poin\n";
		client.open( uri, source );

		const auto position = client.posAfter( uri, "import Poin" );
		const CompletionResult completion = client.completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Point" ) );
	}

	TEST_F( LspClientE2e, ModulesPathFromInitializationOptions ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-modpath.urn";
		const std::string source = "package e2e\n\nfrom uranite.\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "from uranite." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "io" ) );
		EXPECT_TRUE( hasItem( completion.items, "collection" ) );
	}

	TEST_F( LspClientE2e, ModulesPathFromEnvironmentOnly ) {
		std::unique_ptr<LspTestClient> client = this->neovim();
		const std::string uri = "file:///tmp/uranite-e2e-envmod.urn";
		const std::string source = "package e2e\n\nfrom uranite.\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "from uranite." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "io" ) );
		EXPECT_TRUE( hasItem( completion.items, "math" ) );
	}

	TEST_F( LspClientE2e, ManifestDrivenWorkspaceResolution ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-manifest.urn";
		const std::string source = "package e2e\n\nfrom mypkg.geometry import \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Point" ) );
		EXPECT_TRUE( hasItem( completion.items, "Circle" ) );
		EXPECT_TRUE( hasItem( completion.items, "distance" ) );
	}

	TEST_F( LspClientE2e, MalformedFrameDoesNotKillSession ) {
		LspTestClient client( LspTestClient::Profile::VsCode, this->workspace.root() );
		client.sendBytes( "this is not a frame\r\n" );
		const int id = client.rawId();
		client.request( id, "initialize",
			fmt::format( R"({{"processId":null,"rootUri":"{}","capabilities":{{}}}})",
				"file://" + this->workspace.root() ) );
		// The garbage line is absorbed as a stray header; the initialize frame
		// right behind it is still parsed and answered in the same step.
		client.stepOnce();
		const std::optional<llvm::json::Value> init = client.takeResponse( id );
		EXPECT_TRUE( init.has_value() );

		const std::string uri = "file:///tmp/uranite-e2e-malformed.urn";
		client.open( uri, "package e2e\n" );
		const HoverView hover = client.hover( uri, 0, 1 );
		EXPECT_FALSE( hover.valid );

		// A framed body with invalid JSON yields a ParseError but the session
		// keeps answering subsequent requests.
		client.sendRaw( "not json at all" );
		client.stepOnce();
		const int after = client.rawId();
		client.request( after, "shutdown", "{}" );
		client.stepOnce();
		const std::optional<llvm::json::Value> shutdown = client.takeResponse( after );
		EXPECT_TRUE( shutdown.has_value() );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientTyping (blueprint section 1 - live typing and sync)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, LiveTypingSequenceNarrowsCompletions ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-typing.urn";

		const char* const stages[] = { "Hash", "HashM", "HashMa" };
		for( const char* stage : stages ) {
			const std::string source = fmt::format(
				"package e2e\n\npublic function main() -> I32:\n\t{}\n\treturn 0\n", stage );
			if( stage == stages[ 0 ] ) {
				client->open( uri, source );
			}
			else {
				client->change( uri, source );
			}

			const auto position = client->posAfter( uri, fmt::format( "\t{}", stage ) );
			const CompletionResult completion = client->completion( uri, position.first, position.second );
			ASSERT_TRUE( completion.ok );
			const CompletionItemView* item = findItem( completion.items, "HashMap" );
			ASSERT_NE( item, nullptr );
			// The symbol is exported both by its defining module and by the
			// uranite.collection __mod__ re-export; either source is correct.
			EXPECT_EQ( item->detail.rfind( "uranite.collection", 0 ), 0u );
		}
	}

	TEST_F( LspClientE2e, ClientSideIncrementalEditsSyncAsRangeEvents ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		ASSERT_EQ( client->changeKind(), 2 );

		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto anchor = client->posAfter( uri, "new Point( 5, 5 ) )" );
		client->applyEdits( uri, { LspTestClient::ClientEdit{
			anchor.first, anchor.second, anchor.first, anchor.second, "\n\tI64 fresh = 4\n\tI64 pick = fresh" } } );

		const auto usage = client->posAfter( uri, "pick = " );
		const HoverView hover = client->hover( uri, usage.first, usage.second + 1 );
		EXPECT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "fresh" ), std::string::npos );

		const LocationView definition = client->definition( uri, usage.first, usage.second + 1 );
		EXPECT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
	}

	TEST_F( LspClientE2e, RawIncrementalRangeFramesAreAppliedByTheServer ) {
		// G2: raw Neovim-style range frames must splice the document, never
		// replace the whole buffer with the snippet text.
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto anchor = client->posAfter( uri, "new Point( 5, 5 ) )" );
		const LspTestClient::ClientEdit splice{ anchor.first, anchor.second, anchor.first, anchor.second,
			"\n\tI64 fresh = 4\n\tI64 pick = fresh" };
		client->rawChange( uri, 2, fmt::format(
			R"({{"range":{{"start":{{"line":{},"character":{}}},"end":{{"line":{},"character":{}}}}},"text":"\n\tI64 fresh = 4\n\tI64 pick = fresh"}})",
			anchor.first, anchor.second, anchor.first, anchor.second ) );
		client->spliceLocally( uri, splice );

		// The rest of the document survives the incremental edit.
		const HoverView userHover = client->hover( uri, client->posOf( uri, "Circle user" ).first,
			client->posOf( uri, "Circle user" ).second + 2 );
		EXPECT_TRUE( userHover.valid );

		const auto usage = client->posAfter( uri, "pick = " );
		const HoverView freshHover = client->hover( uri, usage.first, usage.second + 1 );
		EXPECT_TRUE( freshHover.valid );
		EXPECT_NE( freshHover.value.find( "fresh" ), std::string::npos );
	}

	TEST_F( LspClientE2e, UnicodeEmojiColumnsAccurateUnderUtf16 ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		ASSERT_EQ( client->encoding(), "utf-16" );
		const std::string uri = this->workspace.uri( "src/mypkg/emoji.urn" );
		client->open( uri, emojiSource );

		// Line 6: "\tString joined = \"🚀\" + banner" - banner sits at UTF-16
		// column 24, which is byte column 26. Only correct surrogate math reaches it.
		const HoverView hover = client->hover( uri, 6, 24 );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "banner" ), std::string::npos );

		const LocationView definition = client->definition( uri, 6, 24 );
		// Exact declared identifier token (compiler nameSource spans).
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		EXPECT_EQ( definition.startLine, 5u );
		EXPECT_EQ( definition.startCol, 8u );
		EXPECT_EQ( definition.endLine, 5u );
		EXPECT_EQ( definition.endCol, 14u );
	}

	TEST_F( LspClientE2e, UnicodeEmojiColumnsAccurateUnderUtf8 ) {
		std::unique_ptr<LspTestClient> client = this->neovim();
		ASSERT_EQ( client->encoding(), "utf-8" );
		const std::string uri = this->workspace.uri( "src/mypkg/emoji.urn" );
		client->open( uri, emojiSource );

		// Same line as the utf-16 case: banner is at UTF-8 byte column 26.
		const HoverView hover = client->hover( uri, 6, 26 );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "banner" ), std::string::npos );

		const LocationView definition = client->definition( uri, 6, 26 );
		// Exact declared identifier token under the negotiated utf-8 columns.
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		EXPECT_EQ( definition.startLine, 5u );
		EXPECT_EQ( definition.startCol, 8u );
		EXPECT_EQ( definition.endLine, 5u );
		EXPECT_EQ( definition.endCol, 14u );
	}

	TEST_F( LspClientE2e, BrokenBufferMidTypingStillResponds ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-broken.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 total = compute(\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "return 0" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		EXPECT_TRUE( completion.ok );

		const HoverView hover = client->hover( uri, client->posOf( uri, "total" ).first,
			client->posOf( uri, "total" ).second + 1 );
		EXPECT_FALSE( hover.valid );

		const LocationView definition = client->definition( uri, client->posOf( uri, "total" ).first,
			client->posOf( uri, "total" ).second + 1 );
		EXPECT_FALSE( definition.valid );

		const SignatureResult signature = client->signatureHelp( uri, client->posAfter( uri, "compute(" ).first,
			client->posAfter( uri, "compute(" ).second );
		EXPECT_TRUE( signature.ok );
	}

	TEST_F( LspClientE2e, UnsavedOverlayDrivesCrossFileQueries ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string geometryUri = this->workspace.uri( "src/mypkg/geometry.urn" );
		const std::string mainUri = this->workspace.uri( "src/mypkg/main.urn" );

		client->open( geometryUri, geometrySource );
		const LocationView before = client->definition( geometryUri, client->posOf( geometryUri, "distance( Point" ).first,
			client->posOf( geometryUri, "distance( Point" ).second + 1 );
		ASSERT_TRUE( before.valid );

		// Unsaved edit: insert a comment line above the whole file, shifting
		// every definition down by one line. The disk file keeps the old text.
		client->applyEdits( geometryUri, { LspTestClient::ClientEdit{ 0, 0, 0, 0, "# shifted\n" } } );
		client->open( mainUri, mainSource );

		const LocationView after = client->definition( mainUri, client->posOf( mainUri, "distance( user.origin" ).first,
			client->posOf( mainUri, "distance( user.origin" ).second + 1 );
		ASSERT_TRUE( after.valid );
		EXPECT_EQ( after.uri, geometryUri );
		EXPECT_EQ( after.startLine, before.startLine + 1 );
	}

	TEST_F( LspClientE2e, SymlinkedWorkspacePathsResolveCanonically ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "self/src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const HoverView hover = client->hover( uri, client->posOf( uri, "Circle user" ).first,
			client->posOf( uri, "Circle user" ).second + 2 );
		EXPECT_TRUE( hover.valid );

		const LocationView definition = client->definition( uri, client->posOf( uri, "getUser()" ).first,
			client->posOf( uri, "getUser()" ).second + 1 );
		ASSERT_TRUE( definition.valid );
		EXPECT_NE( definition.uri.find( "src/mypkg/main.urn" ), std::string::npos );

		const auto access = client->posAfter( uri, "user." );
		const CompletionResult completion = client->completion( uri, access.first, access.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "radius" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionModuleSystem (blueprint section 2.1)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, AfterPackageKeywordResponds ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-package.urn";
		const std::string source = "package myp\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "package myp" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// No dedicated PackagePath context exists yet; the response must still be
		// a valid, non-empty completion list (auto-imports + keywords).
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
	}

	TEST_F( LspClientE2e, AfterImportKeywordListsAllRoots ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-importroot.urn";
		const std::string source = "package e2e\n\nimport \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "mypkg" ) );
		EXPECT_TRUE( hasItem( completion.items, "io" ) );
		EXPECT_TRUE( hasItem( completion.items, "collection" ) );
	}

	TEST_F( LspClientE2e, HierarchicalImportPathUranite ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-importuranite.urn";
		const std::string source = "package e2e\n\nimport uranite.\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import uranite." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "io" ) );
		EXPECT_TRUE( hasItem( completion.items, "collection" ) );
		EXPECT_TRUE( hasItem( completion.items, "memory" ) );
	}

	TEST_F( LspClientE2e, HierarchicalImportPathWorkspace ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-importmypkg.urn";
		const std::string source = "package e2e\n\nimport mypkg.\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import mypkg." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "geometry" ) );
		EXPECT_TRUE( hasItem( completion.items, "services" ) );
		EXPECT_TRUE( hasItem( completion.items, "main" ) );

		const std::string secondUri = "file:///tmp/uranite-e2e-importservices.urn";
		const std::string secondSource = "package e2e\n\nimport mypkg.services.\n";
		client->open( secondUri, secondSource );
		const auto nested = client->posAfter( secondUri, "import mypkg.services." );
		const CompletionResult nestedCompletion = client->completion( secondUri, nested.first, nested.second );
		ASSERT_TRUE( nestedCompletion.ok );
		EXPECT_TRUE( hasItem( nestedCompletion.items, "render" ) );
	}

	TEST_F( LspClientE2e, FromImportListsExportedSymbols ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-fromio.urn";
		const std::string source = "package e2e\n\nfrom uranite.io import \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "BinaryReader" ) );
		EXPECT_TRUE( hasItem( completion.items, "BufferedWriter" ) );
		EXPECT_TRUE( hasItem( completion.items, "File" ) );
	}

	TEST_F( LspClientE2e, FromImportContinuationAfterComma ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-fromcomma.urn";
		const std::string source = "package e2e\n\nfrom mypkg.geometry import Point, \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import Point, " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Circle" ) );
		EXPECT_TRUE( hasItem( completion.items, "Color" ) );
		EXPECT_TRUE( hasItem( completion.items, "distance" ) );
	}

	TEST_F( LspClientE2e, ExportBlockListsLocalSymbols ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-export.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function alpha() -> I32:\n"
			"\treturn 0\n"
			"\n"
			"public class Beta:\n"
			"\tpublic I64 value = 0\n"
			"\n"
			"export { al }\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "export { al" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// G15: the file's own top-level symbols are offered inside export blocks.
		EXPECT_TRUE( hasItem( completion.items, "alpha" ) );
		EXPECT_TRUE( hasItem( completion.items, "Beta" ) );
	}

	TEST_F( LspClientE2e, StarAndAliasImportForms ) {
		std::unique_ptr<LspTestClient> client = this->vscode();

		const std::string starUri = "file:///tmp/uranite-e2e-star.urn";
		const std::string starSource = "package e2e\n\nfrom uranite.io import *\n";
		client->open( starUri, starSource );
		const auto starPosition = client->posAfter( starUri, "import *" );
		const CompletionResult starCompletion = client->completion( starUri, starPosition.first, starPosition.second );
		EXPECT_TRUE( starCompletion.ok );

		const std::string aliasUri = "file:///tmp/uranite-e2e-alias.urn";
		const std::string aliasSource = "package e2e\n\nimport uranite.io as \n";
		client->open( aliasUri, aliasSource );
		const auto aliasPosition = client->posAfter( aliasUri, "as " );
		const CompletionResult aliasCompletion = client->completion( aliasUri, aliasPosition.first, aliasPosition.second );
		EXPECT_TRUE( aliasCompletion.ok );

		// G4: brace-list imports merge the new symbol before the closing brace.
		const std::string braceUri = "file:///tmp/uranite-e2e-braceimport.urn";
		const std::string braceSource =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import { Point }\n"
			"\n"
			"public function main() -> I32:\n"
			"\tCir\n"
			"\treturn 0\n";
		client->open( braceUri, braceSource );
		const auto bracePosition = client->posOf( braceUri, "\tCir", 3 );
		const CompletionResult braceCompletion = client->completion( braceUri, bracePosition.first, bracePosition.second );
		ASSERT_TRUE( braceCompletion.ok );
		EXPECT_TRUE( hasItem( braceCompletion.items, "Circle" ) );
	}

TEST_F( LspClientE2e, ModifiersInsideClassBody ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-classbody.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Box:\n"
			"\t\n";
		client->open( uri, source );

		const CompletionResult completion = client->completion( uri, 3, 1 );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "public" ) );
		EXPECT_TRUE( hasItem( completion.items, "private" ) );
		EXPECT_TRUE( hasItem( completion.items, "protect" ) );
	}

	TEST_F( LspClientE2e, ProtectModifierParity ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-protect.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Box:\n"
			"\tprot\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tprot" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// G3: the grammar keyword is "protect"; "protected" must never be offered.
		EXPECT_TRUE( hasItem( completion.items, "protect" ) );
		EXPECT_FALSE( hasItem( completion.items, "protected" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionTypes (blueprint section 2.3)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, ParameterTypeAnnotation ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-paramtype.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function probe( I64 a, I6 b ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		// Cursor inside the type token so tree-sitter resolves the type node.
		const auto position = client->posOf( uri, "I64 a, I6", 8 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// G5: builtin types are offered in type positions.
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
		EXPECT_TRUE( hasItem( completion.items, "String" ) );
		EXPECT_TRUE( hasItem( completion.items, "F64" ) );
	}

	TEST_F( LspClientE2e, ReturnTypeAnnotation ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-rettype.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function probe() -> I6:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "-> I6", 4 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
		EXPECT_TRUE( hasItem( completion.items, "Boolean" ) );
	}

	TEST_F( LspClientE2e, VariableDeclarationType ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-vartype.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI6 count = 0\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tI6 count", 2 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
	}

	TEST_F( LspClientE2e, ExtendsPosition ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-extends.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Shape\n"
			"\n"
			"public class Ring extends Sha:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "extends Sha", 10 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Shape" ) );
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
	}

	TEST_F( LspClientE2e, ImplementsPosition ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-implements.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Drawable, Point\n"
			"\n"
			"public class Ring implements Drawable:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "implements Drawable", 19 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Drawable" ) );

		// NOTE: the trait-implementation declaration form
		// ("implements <trait> for <type>:") drives the compiler parser into a
		// pathological allocation (upwards of a gigabyte before std::bad_alloc);
		// the server survives it via the bad_alloc guard, but the construct is
		// left out of fixtures on purpose. Tracked as an upstream compiler bug.
	}

	TEST_F( LspClientE2e, GenericConstraintPosition ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-constraint.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Shape\n"
			"\n"
			"public class Box<T: Sha>:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "T: Sha", 5 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Shape" ) );
	}

	TEST_F( LspClientE2e, PrimitiveAndBuiltinTypes ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-builtins.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function probe( I6 a ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "probe( I6", 8 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		static const char* const expected[] = {
			"I8", "I16", "I32", "I64", "Int", "U8", "U16", "U32", "U64",
			"F32", "F64", "Bool", "Boolean", "String", "Char", "Void", "Any", "Meta" };
		for( const char* builtin : expected ) {
			EXPECT_TRUE( hasItem( completion.items, builtin ) ) << "missing builtin type: " << builtin;
		}
	}

	TEST_F( LspClientE2e, OptionalTypeForms ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-optional.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function probe( ?I6 flag, I6? alt ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto prefixPosition = client->posOf( uri, "probe( ?I6", 9 );
		const CompletionResult prefixCompletion = client->completion( uri, prefixPosition.first, prefixPosition.second );
		ASSERT_TRUE( prefixCompletion.ok );
		EXPECT_TRUE( hasItem( prefixCompletion.items, "I64" ) );

		const auto postfixPosition = client->posOf( uri, "flag, I6", 7 );
		const CompletionResult postfixCompletion = client->completion( uri, postfixPosition.first, postfixPosition.second );
		ASSERT_TRUE( postfixCompletion.ok );
		EXPECT_TRUE( hasItem( postfixCompletion.items, "I64" ) );
	}

	TEST_F( LspClientE2e, ReferenceTypeForms ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-reference.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function borrow( &I6 cell, &mut I6 other ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto first = client->posOf( uri, "borrow( &I6", 11 );
		const CompletionResult firstCompletion = client->completion( uri, first.first, first.second );
		ASSERT_TRUE( firstCompletion.ok );
		EXPECT_TRUE( hasItem( firstCompletion.items, "I64" ) );

		const auto second = client->posOf( uri, "&mut I6", 6 );
		const CompletionResult secondCompletion = client->completion( uri, second.first, second.second );
		ASSERT_TRUE( secondCompletion.ok );
		EXPECT_TRUE( hasItem( secondCompletion.items, "I64" ) );
	}

	TEST_F( LspClientE2e, NestedGenericArguments ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-nestedgeneric.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.generic import Box, Pair\n"
			"\n"
			"public function store( Pair<String, Box> bag ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "Pair<String, Box", 15 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "Box" ) );
	}

	TEST_F( LspClientE2e, UnionTypeTail ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-union.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function pick( I64 | Str value ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "I64 | Str", 8 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "String" ) );
	}

	TEST_F( LspClientE2e, TupleTypeElement ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-tuple.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function pair( ( I64, Stri ) out ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "I64, Stri", 8 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "String" ) );
	}

	TEST_F( LspClientE2e, ArrayTypeElement ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-arraytype.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function batch( [ I6; 4 ] cells ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "[ I6", 3 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
	}

	TEST_F( LspClientE2e, CallableTypeArgument ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-callable.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function apply( Callable<I6, <I64>> fn ) -> Void:\n"
			"\tpass\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "Callable<I6", 10 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "I64" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionScope (blueprint section 2.4)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, LocalVariablesAndShadowing ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-locals.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 total = 1\n"
			"\tif total > 0:\n"
			"\t\tI64 inner = 2\n"
			"\t\tI64 echo = total\n"
			"\t\treturn echo\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "I64 echo = total", 16 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// Both the outer and the nested-block local stay reachable from the
		// inner scope; shadowing does not hide the outer symbol.
		EXPECT_TRUE( hasItem( completion.items, "total" ) );
		EXPECT_TRUE( hasItem( completion.items, "inner" ) );
	}

	TEST_F( LspClientE2e, FunctionParametersOffered ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-params.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function scale( I64 factor, I64 offset ) -> I64:\n"
			"\treturn fact\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "return fact", 9 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "factor" ) );
		EXPECT_TRUE( hasItem( completion.items, "offset" ) );
	}

	TEST_F( LspClientE2e, SelfAndParentMembersInScope ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-classscope.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\tprotect I64 depth = 0\n"
			"\n"
			"\tpublic function grow( self ) -> Void:\n"
			"\t\tsize = depth\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "size = depth", 9 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "size" ) );
		EXPECT_TRUE( hasItem( completion.items, "depth" ) );
	}

	TEST_F( LspClientE2e, EnclosingClassMembersUnqualified ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-methodscope.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"\tpublic function tune( self ) -> Void:\n"
			"\t\tpass\n"
			"\n"
			"\tpublic function grow( self ) -> Void:\n"
			"\t\tsize = tune\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "size = tune", 10 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "tune" ) );
		EXPECT_TRUE( hasItem( completion.items, "size" ) );
	}

	TEST_F( LspClientE2e, PreludeBuiltinsOffered ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-prelude.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "return " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "None" ) );
		EXPECT_TRUE( hasItem( completion.items, "True" ) );
		EXPECT_TRUE( hasItem( completion.items, "False" ) );
	}

	TEST_F( LspClientE2e, AutoImportStdlibInsertsAfterPackage ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-autoimport.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMa\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tHashMa", 6 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* item = findItem( completion.items, "HashMap" );
		ASSERT_NE( item, nullptr );
		// Shortest aggregate module wins (uranite.collection re-exports it).
		EXPECT_EQ( item->detail.rfind( "uranite.collection", 0 ), 0u );
		ASSERT_TRUE( item->hasAdditionalEdits );
		ASSERT_EQ( item->edits.size(), 1u );
		EXPECT_EQ( item->edits[ 0 ].startLine, 2u );
		EXPECT_EQ( item->edits[ 0 ].startCol, 0u );
		EXPECT_EQ( item->edits[ 0 ].endLine, 2u );
		EXPECT_EQ( item->edits[ 0 ].endCol, 0u );
		EXPECT_EQ( item->edits[ 0 ].newText, "from uranite.collection import HashMap\n" );
	}

	TEST_F( LspClientE2e, AutoImportRespectsLeadingDoccomments ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-autoimportdoc.urn";
		const std::string source =
			"# leading comment\n"
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMa\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tHashMa", 6 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* item = findItem( completion.items, "HashMap" );
		ASSERT_NE( item, nullptr );
		ASSERT_TRUE( item->hasAdditionalEdits );
		// The comment header is skipped; the import lands after package + blank.
		EXPECT_EQ( item->edits[ 0 ].startLine, 3u );
	}

	TEST_F( LspClientE2e, AutoImportMergesIntoExistingFromImport ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-automerge.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.io import BinaryReader\n"
			"\n"
			"public function main() -> I32:\n"
			"\tBufferedWri\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tBufferedWri", 12 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* item = findItem( completion.items, "BufferedWriter" );
		ASSERT_NE( item, nullptr );
		ASSERT_TRUE( item->hasAdditionalEdits );
		ASSERT_EQ( item->edits.size(), 1u );
		EXPECT_EQ( item->edits[ 0 ].startLine, 2u );
		// Merge is a zero-width insertion at the end of the existing list.
		EXPECT_EQ( item->edits[ 0 ].startCol, item->edits[ 0 ].endCol );
		EXPECT_EQ( item->edits[ 0 ].newText, ", BufferedWriter" );
	}

	TEST_F( LspClientE2e, AutoImportTwoSymbolsSameModuleChainMerge ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-chainmerge.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.io import BinaryReader\n"
			"\n"
			"public function main() -> I32:\n"
			"\t\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\t\n\treturn", 1 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* writer = findItem( completion.items, "BinaryWriter" );
		ASSERT_NE( writer, nullptr );
		ASSERT_TRUE( writer->hasAdditionalEdits );
		EXPECT_EQ( writer->edits[ 0 ].newText, ", BinaryWriter" );
		const CompletionItemView* reader = findItem( completion.items, "BufferedReader" );
		ASSERT_NE( reader, nullptr );
		ASSERT_TRUE( reader->hasAdditionalEdits );
		EXPECT_EQ( reader->edits[ 0 ].newText, ", BufferedReader" );
		const CompletionItemView* last = findItem( completion.items, "BufferedWriter" );
		ASSERT_NE( last, nullptr );
		ASSERT_TRUE( last->hasAdditionalEdits );
		EXPECT_EQ( last->edits[ 0 ].newText, ", BufferedWriter" );
	}

	TEST_F( LspClientE2e, AutoImportSkipsAlreadyImportedSymbols ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-alreadyimported.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle\n"
			"\n"
			"public function main() -> I32:\n"
			"\t\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\t\n\treturn", 1 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		for( const CompletionItemView& item : completion.items ) {
			if( item.label == "Circle" ) {
				EXPECT_NE( item.detail, "mypkg.geometry" );
			}
		}
		const CompletionItemView* point = findItem( completion.items, "Point" );
		ASSERT_NE( point, nullptr );
		EXPECT_EQ( point->detail, "mypkg.geometry" );
		EXPECT_TRUE( point->hasAdditionalEdits );
		EXPECT_EQ( point->edits[ 0 ].newText, ", Point" );
	}

	TEST_F( LspClientE2e, ResolveEnrichesDocumentationAndEdits ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-resolve.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMa\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tHashMa", 6 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* item = findItem( completion.items, "HashMap" );
		ASSERT_NE( item, nullptr );
		ASSERT_TRUE( item->hasData );

		const llvm::json::Object resolved = client->resolve( *item );
		const auto documentation = resolved.getString( "documentation" );
		ASSERT_TRUE( documentation.has_value() );
		// G13: the stdlib docstring pipeline now surfaces the real class docs.
		EXPECT_NE( documentation->str().find( "Hash-based associative map" ), std::string::npos );
	}

	TEST_F( LspClientE2e, ResolveIsIdempotentAcrossRepeatedRequests ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-resolveidem.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMa\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "\tHashMa", 6 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* item = findItem( completion.items, "HashMap" );
		ASSERT_NE( item, nullptr );

		const llvm::json::Object first = client->resolve( *item );
		const llvm::json::Object second = client->resolve( *item );
		const auto firstDoc = first.getString( "documentation" );
		const auto secondDoc = second.getString( "documentation" );
		ASSERT_TRUE( firstDoc.has_value() );
		ASSERT_TRUE( secondDoc.has_value() );
		EXPECT_EQ( firstDoc->str(), secondDoc->str() );
		const llvm::json::Array* firstEdits = first.getArray( "additionalTextEdits" );
		const llvm::json::Array* secondEdits = second.getArray( "additionalTextEdits" );
		ASSERT_NE( firstEdits, nullptr );
		ASSERT_NE( secondEdits, nullptr );
		EXPECT_EQ( firstEdits->size(), secondEdits->size() );
	}

	TEST_F( LspClientE2e, ResolveUnknownItemPassthrough ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-resolveunknown.urn";
		const std::string source = "package e2e\n\n";
		client->open( uri, source );

		const CompletionResult completion = client->completion( uri, 2, 0 );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* keyword = findItem( completion.items, "public" );
		ASSERT_NE( keyword, nullptr );
		EXPECT_FALSE( keyword->hasData );

		const llvm::json::Object resolved = client->resolve( *keyword );
		const auto label = resolved.getString( "label" );
		ASSERT_TRUE( label.has_value() );
		EXPECT_EQ( label->str(), "public" );
		EXPECT_TRUE( resolved.getString( "documentation" ).has_value() == false );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionMembers (blueprint section 2.5)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, InstanceMemberAccessAndVisibility ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		// Member completion on user.origin from outside any class: private and
		// protected members of the hierarchy must be filtered.
		const auto position = client->posOf( uri, "user.origin", 6 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "origin" ) );
		EXPECT_TRUE( hasItem( completion.items, "radius" ) );
		EXPECT_TRUE( hasItem( completion.items, "describe" ) );
		EXPECT_FALSE( hasItem( completion.items, "hidden" ) );
		EXPECT_FALSE( hasItem( completion.items, "area" ) );
	}

	TEST_F( LspClientE2e, SelfMemberAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-selfmember.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\tprivate I64 secret = 1\n"
			"\n"
			"\tpublic function grow( self ) -> Void:\n"
			"\t\tself.size = self.secre\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "self.secre", 9 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// Inside the class through self: private members stay reachable.
		EXPECT_TRUE( hasItem( completion.items, "secret" ) );
		EXPECT_TRUE( hasItem( completion.items, "size" ) );
	}

	TEST_F( LspClientE2e, ParentMemberAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-parentmember.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Base:\n"
			"\tpublic I64 root = 0\n"
			"\tprotect I64 middle = 1\n"
			"\n"
			"public class Leaf extends Base:\n"
			"\tpublic function grow( self ) -> Void:\n"
			"\t\tparent.middle = parent.roo\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "parent.roo", 9 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "root" ) );
		EXPECT_TRUE( hasItem( completion.items, "middle" ) );
	}

	TEST_F( LspClientE2e, StaticNamespaceAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-staticaccess.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"public function main() -> I32:\n"
			"\tNode::\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tNode::" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// G7: "::" has no grammar support; the classifier wires afterDoubleColon
		// and the server answers keyword/identifier completions gracefully.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
		EXPECT_TRUE( hasItem( completion.items, "new" ) );
	}

	TEST_F( LspClientE2e, EnumVariantAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-enumaccess.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Color\n"
			"\n"
			"public function pick() -> Color:\n"
			"\treturn Color.RED\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "Color.RED", 7 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		const CompletionItemView* red = findItem( completion.items, "RED" );
		ASSERT_NE( red, nullptr );
		EXPECT_EQ( red->kind, 20 );
		EXPECT_TRUE( hasItem( completion.items, "GREEN" ) );
		EXPECT_TRUE( hasItem( completion.items, "BLUE" ) );
	}

	TEST_F( LspClientE2e, ChainedCallResultAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-chained.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle, Point\n"
			"\n"
			"public function getUser() -> Circle:\n"
			"\treturn new Circle( new Point( 1, 2 ), 3 )\n"
			"\n"
			"public function main() -> I32:\n"
			"\tgetUser().describe()\n"
			"\tI64 peek = getUser().radius\n"
			"\treturn 0\n";
		client->open( uri, source );

		// Member completion through the chained access (the analyzer's member
		// completion hook fires for access expressions; method-call positions
		// rely on the same index via hover/definition below).
		const auto access = client->posOf( uri, "getUser().radius", 12 );
		const CompletionResult completion = client->completion( uri, access.first, access.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "radius" ) );
		EXPECT_TRUE( hasItem( completion.items, "describe" ) );

		// Hover lands on the resolved chained method member.
		const auto position = client->posOf( uri, "getUser().describe", 14 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "describe" ), std::string::npos );
		EXPECT_NE( hover.value.find( "method " ), std::string::npos );

		// Go-to-definition through the chain jumps to Circle's override.
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_NE( definition.uri.find( "src/mypkg/geometry.urn" ), std::string::npos );
		std::size_t describeLine = 0;
		{
			std::size_t found = std::string( geometrySource ).find( "public override function describe" );
			for( std::size_t i = 0; i < found; i++ ) {
				if( geometrySource[ i ] == '\n' ) describeLine++;
			}
		}
		EXPECT_EQ( definition.startLine, describeLine );
	}

	TEST_F( LspClientE2e, OptionalChainAccess ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-optchain.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"public function main() -> I32:\n"
			"\tNode node = new Node()\n"
			"\tnode?.\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tnode?." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// G8: "?." is not a grammar construct; the server must respond gracefully.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionCalls (blueprint section 2.6)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, FirstCallArgument ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-firstarg.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function poke( I64 value ) -> I64:\n"
			"\treturn value\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 cell = 4\n"
			"\tI64 out = poke( cell )\n"
			"\treturn out\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "poke( cell", 8 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "cell" ) );
		EXPECT_TRUE( hasItem( completion.items, "poke" ) );
	}

	TEST_F( LspClientE2e, SecondCallArgument ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-secondarg.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function pair( I64 first, I64 second ) -> I64:\n"
			"\treturn first + second\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 cell = 4\n"
			"\tI64 other = 5\n"
			"\tI64 out = pair( cell, other )\n"
			"\treturn out\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "pair( cell, other", 14 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "cell" ) );
		EXPECT_TRUE( hasItem( completion.items, "other" ) );
	}

	TEST_F( LspClientE2e, ConstructorArguments ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-ctorargs.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle, Point\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 scale = 2\n"
			"\tCircle ring = new Circle( new Point( 0, 0 ), scale )\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "new Point( 0, 0 ), scale", 23 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// "ring" is declared by this very statement, so it is intentionally not
		// in scope inside its own initializer yet.
		EXPECT_TRUE( hasItem( completion.items, "scale" ) );
	}

	TEST_F( LspClientE2e, KeywordArgumentNames ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-kwargs.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic function tune( self, I64 factor ) -> Void:\n"
			"\t\tpass\n"
			"\n"
			"public function main() -> I32:\n"
			"\tNode node = new Node()\n"
			"\tnode.tune( factor = 1 )\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "tune( factor", 10 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// NOTE: keyword-argument NAME completion is not implemented by the
		// compiler frontend yet; the position must still answer scope items.
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "node" ) );
	}

	TEST_F( LspClientE2e, SignatureHelpCountsArguments ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-signature.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function pair( I64 first, I64 second ) -> I64:\n"
			"\treturn first + second\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 cell = 4\n"
			"\tI64 other = 5\n"
			"\tI64 out = pair( cell, other )\n"
			"\treturn out\n";
		client->open( uri, source );

		const auto first = client->posOf( uri, "pair( cell", 8 );
		const SignatureResult firstHelp = client->signatureHelp( uri, first.first, first.second );
		ASSERT_TRUE( firstHelp.ok );
		ASSERT_TRUE( firstHelp.valid );
		EXPECT_NE( firstHelp.label.find( "pair" ), std::string::npos );
		EXPECT_EQ( firstHelp.activeParameter, 0 );

		const auto second = client->posOf( uri, "pair( cell, other", 14 );
		const SignatureResult secondHelp = client->signatureHelp( uri, second.first, second.second );
		ASSERT_TRUE( secondHelp.ok );
		ASSERT_TRUE( secondHelp.valid );
		EXPECT_EQ( secondHelp.activeParameter, 1 );
	}

	TEST_F( LspClientE2e, StructInitFieldNames ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-structinit.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\t{ size: 2, depth: 3 }\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "{ size: 2", 4 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// G9: brace bodies classify as StructInit (the grammar has no struct
		// literal; construction is "new Node( ... )"). The response must be
		// valid and non-empty.
		// NOTE: assigning a brace literal to a class-typed variable crashes the
		// compiler inside Registry::isAssignable; that form is left out of
		// fixtures on purpose and tracked as an upstream compiler bug.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionControlFlow (blueprint section 2.7)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, IfElifElseConditions ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-ifelif.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function decide( I64 flag ) -> I32:\n"
			"\tI64 value = flag\n"
			"\tif value > 0:\n"
			"\t\tpass\n"
			"\telif value > 1:\n"
			"\t\tpass\n"
			"\telse:\n"
			"\t\tvalue\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto ifPosition = client->posOf( uri, "if value > 0", 5 );
		const CompletionResult ifCompletion = client->completion( uri, ifPosition.first, ifPosition.second );
		ASSERT_TRUE( ifCompletion.ok );
		EXPECT_TRUE( hasItem( ifCompletion.items, "value" ) );
		EXPECT_TRUE( hasItem( ifCompletion.items, "flag" ) );

		const auto elifPosition = client->posOf( uri, "elif value > 1", 7 );
		const CompletionResult elifCompletion = client->completion( uri, elifPosition.first, elifPosition.second );
		ASSERT_TRUE( elifCompletion.ok );
		EXPECT_TRUE( hasItem( elifCompletion.items, "value" ) );

		const auto elsePosition = client->posOf( uri, "\t\tvalue", 4 );
		const CompletionResult elseCompletion = client->completion( uri, elsePosition.first, elsePosition.second );
		ASSERT_TRUE( elseCompletion.ok );
		EXPECT_TRUE( hasItem( elseCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, WhileConditionAndBody ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-while.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function spin( I64 value ) -> I32:\n"
			"\twhile value > 0:\n"
			"\t\tvalue\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto condition = client->posOf( uri, "while value > 0", 7 );
		const CompletionResult conditionCompletion = client->completion( uri, condition.first, condition.second );
		ASSERT_TRUE( conditionCompletion.ok );
		EXPECT_TRUE( hasItem( conditionCompletion.items, "value" ) );

		const auto body = client->posOf( uri, "\t\tvalue", 4 );
		const CompletionResult bodyCompletion = client->completion( uri, body.first, body.second );
		ASSERT_TRUE( bodyCompletion.ok );
		EXPECT_TRUE( hasItem( bodyCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, ForInBindingAndIterable ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-forin.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function walk( I64 value ) -> Void:\n"
			"\tI64 total = 0\n"
			"\tfor I64 item in 0...3:\n"
			"\t\ttotal = value\n"
			"\tfor I64 k, I64 v in 0...3:\n"
			"\t\ttotal = k\n";
		client->open( uri, source );

		const auto binding = client->posOf( uri, "for I64 item", 6 );
		const CompletionResult bindingCompletion = client->completion( uri, binding.first, binding.second );
		ASSERT_TRUE( bindingCompletion.ok );
		EXPECT_TRUE( hasItem( bindingCompletion.items, "I64" ) );

		const auto iterable = client->posOf( uri, "total = value", 10 );
		const CompletionResult iterableCompletion = client->completion( uri, iterable.first, iterable.second );
		ASSERT_TRUE( iterableCompletion.ok );
		EXPECT_TRUE( hasItem( iterableCompletion.items, "value" ) );
		EXPECT_TRUE( hasItem( iterableCompletion.items, "item" ) );

		const auto destructured = client->posOf( uri, "for I64 k, I64 v", 14 );
		const CompletionResult destructuredCompletion = client->completion( uri, destructured.first, destructured.second );
		ASSERT_TRUE( destructuredCompletion.ok );
		EXPECT_TRUE( hasItem( destructuredCompletion.items, "I64" ) );

		const auto secondBinding = client->posOf( uri, "total = k", 9 );
		const CompletionResult secondCompletion = client->completion( uri, secondBinding.first, secondBinding.second );
		ASSERT_TRUE( secondCompletion.ok );
		EXPECT_TRUE( hasItem( secondCompletion.items, "k" ) );
	}

	TEST_F( LspClientE2e, MatchSubjectAndArms ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-match.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function decide( I64 flag ) -> I64:\n"
			"\tI64 value = flag\n"
			"\tI64 out = match value in 1 => value, * => 0\n"
			"\treturn out\n";
		client->open( uri, source );

		const auto subject = client->posOf( uri, "match value in", 7 );
		const CompletionResult subjectCompletion = client->completion( uri, subject.first, subject.second );
		ASSERT_TRUE( subjectCompletion.ok );
		EXPECT_TRUE( hasItem( subjectCompletion.items, "value" ) );
		EXPECT_TRUE( hasItem( subjectCompletion.items, "flag" ) );

		const auto arm = client->posOf( uri, "1 => value", 7 );
		const CompletionResult armCompletion = client->completion( uri, arm.first, arm.second );
		ASSERT_TRUE( armCompletion.ok );
		EXPECT_TRUE( hasItem( armCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, SwitchCaseBlocks ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-switch.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function decide( I64 value ) -> I32:\n"
			"\tswitch value:\n"
			"\t\tcase 1:\n"
			"\t\t\tvalue\n"
			"\t\tcase *:\n"
			"\t\t\tpass\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto subject = client->posOf( uri, "switch value", 8 );
		const CompletionResult subjectCompletion = client->completion( uri, subject.first, subject.second );
		ASSERT_TRUE( subjectCompletion.ok );
		EXPECT_TRUE( hasItem( subjectCompletion.items, "value" ) );

		const auto body = client->posOf( uri, "\t\t\tvalue", 5 );
		const CompletionResult bodyCompletion = client->completion( uri, body.first, body.second );
		ASSERT_TRUE( bodyCompletion.ok );
		EXPECT_TRUE( hasItem( bodyCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, TryExceptFinallyRaise ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-tryexcept.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.errors.exception import Exception\n"
			"\n"
			"public function guard( I64 value ) -> I32:\n"
			"\ttry:\n"
			"\t\tpass\n"
			"\texcept Exception as err:\n"
			"\t\traise err\n"
			"\tfinally:\n"
			"\t\tvalue\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto raise = client->posOf( uri, "raise err", 7 );
		const CompletionResult raiseCompletion = client->completion( uri, raise.first, raise.second );
		ASSERT_TRUE( raiseCompletion.ok );
		EXPECT_TRUE( hasItem( raiseCompletion.items, "err" ) );
		EXPECT_TRUE( hasItem( raiseCompletion.items, "value" ) );

		const auto exceptType = client->posOf( uri, "except Exception", 9 );
		const CompletionResult exceptCompletion = client->completion( uri, exceptType.first, exceptType.second );
		ASSERT_TRUE( exceptCompletion.ok );
		EXPECT_TRUE( hasItem( exceptCompletion.items, "I64" ) );

		const auto finallyBody = client->posOf( uri, "\t\tvalue", 4 );
		const CompletionResult finallyCompletion = client->completion( uri, finallyBody.first, finallyBody.second );
		ASSERT_TRUE( finallyCompletion.ok );
		EXPECT_TRUE( hasItem( finallyCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, DeferSingleLineAndBlock ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-defer.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function poke( I64 value ) -> Void:\n"
			"\tpass\n"
			"\n"
			"public function cleanup( I64 value ) -> Void:\n"
			"\tdefer poke( value )\n"
			"\tdefer:\n"
			"\t\tvalue\n"
			"\treturn\n";
		client->open( uri, source );

		const auto single = client->posOf( uri, "poke( value", 8 );
		const CompletionResult singleCompletion = client->completion( uri, single.first, single.second );
		ASSERT_TRUE( singleCompletion.ok );
		EXPECT_TRUE( hasItem( singleCompletion.items, "value" ) );

		const auto block = client->posOf( uri, "\t\tvalue", 4 );
		const CompletionResult blockCompletion = client->completion( uri, block.first, block.second );
		ASSERT_TRUE( blockCompletion.ok );
		EXPECT_TRUE( hasItem( blockCompletion.items, "value" ) );
	}

	TEST_F( LspClientE2e, Comprehensions ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-comprehension.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function gather( I64 value ) -> I64:\n"
			"\tI64 picked = [ value for I64 i in 0...3 if i < value ][0]\n"
			"\treturn picked\n";
		client->open( uri, source );

		const auto element = client->posOf( uri, "[ value", 4 );
		const CompletionResult elementCompletion = client->completion( uri, element.first, element.second );
		ASSERT_TRUE( elementCompletion.ok );
		EXPECT_TRUE( hasItem( elementCompletion.items, "value" ) );

		const auto condition = client->posOf( uri, "< value", 4 );
		const CompletionResult conditionCompletion = client->completion( uri, condition.first, condition.second );
		ASSERT_TRUE( conditionCompletion.ok );
		EXPECT_TRUE( hasItem( conditionCompletion.items, "value" ) );
		EXPECT_TRUE( hasItem( conditionCompletion.items, "i" ) );
	}

	TEST_F( LspClientE2e, LambdaParameterAndBody ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-lambda.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function apply( I64 value ) -> I64:\n"
			"\tCallable<I64, <I64>> fn = lambda I64 x: x + value\n"
			"\treturn fn( 1 )\n";
		client->open( uri, source );

		const auto body = client->posOf( uri, "+ value", 4 );
		const CompletionResult bodyCompletion = client->completion( uri, body.first, body.second );
		ASSERT_TRUE( bodyCompletion.ok );
		EXPECT_TRUE( hasItem( bodyCompletion.items, "value" ) );
		EXPECT_TRUE( hasItem( bodyCompletion.items, "x" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionUnsafeAsm (blueprint section 2.8)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, UnsafeBlockBody ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/services/render.urn" );
		client->open( uri, renderSource );

		const auto stored = client->posOf( uri, "return stored", 9 );
		const CompletionResult completion = client->completion( uri, stored.first, stored.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "stored" ) );
		EXPECT_TRUE( hasItem( completion.items, "value" ) );
	}

	TEST_F( LspClientE2e, AsmArchTargetsOffered ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/services/render.urn" );
		client->open( uri, renderSource );

		// A complete additional arch variant line keeps the asm block parseable
		// (an incomplete bare arch name falls into unclassifiable error recovery);
		// the cursor at the start of the arch name yields every target.
		const auto aarchLine = client->posAfter( uri, "mov x0, x0\" : output" );
		client->applyEdits( uri, { LspTestClient::ClientEdit{
			aarchLine.first, 0, aarchLine.first, 0,
			"\t\triscv64 \"nop\" : output( \"=r\" input ) : input( \"r\" input ) : clobber( \"memory\" )\n" } } );

		const auto arch = client->posOf( uri, "\t\triscv64 \"nop\"", 2 );
		const CompletionResult completion = client->completion( uri, arch.first, arch.second );
		ASSERT_TRUE( completion.ok );
		// G10: arch targets appear inside asm blocks only.
		EXPECT_TRUE( hasItem( completion.items, "x86-64" ) );
		EXPECT_TRUE( hasItem( completion.items, "aarch64" ) );
		EXPECT_TRUE( hasItem( completion.items, "riscv64" ) );
		EXPECT_TRUE( hasItem( completion.items, "arm" ) );

		// And they never leak into normal call-argument completions.
		const std::string mainUri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( mainUri, mainSource );
		const auto call = client->posOf( uri, "distance( user", 10 );
		(void)call;
		const auto mainCall = client->posOf( mainUri, "distance( user", 10 );
		const CompletionResult mainCompletion = client->completion( mainUri, mainCall.first, mainCall.second );
		ASSERT_TRUE( mainCompletion.ok );
		EXPECT_FALSE( hasItem( mainCompletion.items, "x86-64" ) );
		EXPECT_FALSE( hasItem( mainCompletion.items, "aarch64" ) );
	}

	TEST_F( LspClientE2e, AsmOperandPositions ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/services/render.urn" );
		client->open( uri, renderSource );

		const auto output = client->posOf( uri, "output( \"=r\" input ) : input", 13 );
		const CompletionResult outputCompletion = client->completion( uri, output.first, output.second );
		ASSERT_TRUE( outputCompletion.ok );
		EXPECT_FALSE( outputCompletion.items.empty() );

		const auto input = client->posOf( uri, "input( \"r\" input ) : clobber", 12 );
		const CompletionResult inputCompletion = client->completion( uri, input.first, input.second );
		ASSERT_TRUE( inputCompletion.ok );
		EXPECT_FALSE( inputCompletion.items.empty() );

		const auto clobber = client->posOf( uri, "clobber( \"memory\" )", 12 );
		const CompletionResult clobberCompletion = client->completion( uri, clobber.first, clobber.second );
		ASSERT_TRUE( clobberCompletion.ok );
		EXPECT_FALSE( clobberCompletion.items.empty() );
	}

	TEST_F( LspClientE2e, MemoryOperators ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/services/render.urn" );
		client->open( uri, renderSource );

		const auto address = client->posOf( uri, "addressof probe", 13 );
		const CompletionResult addressCompletion = client->completion( uri, address.first, address.second );
		ASSERT_TRUE( addressCompletion.ok );
		EXPECT_TRUE( hasItem( addressCompletion.items, "probe" ) );
		EXPECT_TRUE( hasItem( addressCompletion.items, "c" ) );

		const auto moved = client->posOf( uri, "move cell", 7 );
		const CompletionResult moveCompletion = client->completion( uri, moved.first, moved.second );
		ASSERT_TRUE( moveCompletion.ok );
		EXPECT_TRUE( hasItem( moveCompletion.items, "cell" ) );

		const auto instanceof = client->posOf( uri, "instanceof Circle", 14 );
		const CompletionResult instanceofCompletion = client->completion( uri, instanceof.first, instanceof.second );
		ASSERT_TRUE( instanceofCompletion.ok );
		EXPECT_TRUE( hasItem( instanceofCompletion.items, "Circle" ) );
	}

	TEST_F( LspClientE2e, OwnOperatorParity ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-ownoperator.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 cell = 0\n"
			"\tI64 out = ow\n"
			"\treturn out\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "I64 out = ow", 12 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// G11: "own" (and impl/let/where) are not language keywords; the server
		// must answer without offering any of them.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( hasItem( completion.items, "own" ) );
		EXPECT_FALSE( hasItem( completion.items, "impl" ) );
		EXPECT_FALSE( hasItem( completion.items, "let" ) );
		EXPECT_FALSE( hasItem( completion.items, "where" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientCompletionResilience (blueprint section 2.9)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, TrailingDot ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-trailingdot.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"public function main() -> I32:\n"
			"\tNode node = new Node()\n"
			"\tnode.\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tnode." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// A trailing dot must never break the server; member items appear when
		// the CST can still classify the access.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
		EXPECT_TRUE( hasItem( completion.items, "size" ) );
	}

	TEST_F( LspClientE2e, TrailingDoubleColon ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-trailingcolon.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"public function main() -> I32:\n"
			"\tNode::\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tNode::" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// G7: "::" has no grammar support; the classifier wires afterDoubleColon
		// and the server answers gracefully.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
		EXPECT_TRUE( hasItem( completion.items, "new" ) );
	}

	TEST_F( LspClientE2e, UnclosedGenericBracket ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-unclosedgeneric.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.generic import Box\n"
			"\n"
			"public function main() -> I32:\n"
			"\tBox<I6\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "Box<I6", 5 );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
	}

	TEST_F( LspClientE2e, UnclosedCallParen ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-unclosedcall.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function poke( I64 value ) -> I64:\n"
			"\treturn value\n"
			"\n"
			"public function main() -> I32:\n"
			"\tpoke(\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "\tpoke(" );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		// The looksParseable guard keeps the unbalanced buffer away from the
		// compiler parser (which crashes on it); syntactic completions answer.
		ASSERT_TRUE( completion.ok );
		EXPECT_FALSE( completion.items.empty() );
	}

	TEST_F( LspClientE2e, PartialFromImport ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-partialimport.urn";
		const std::string source = "package e2e\n\nfrom uranite.io import BinaryReader\n";
		client->open( uri, source );

		// Truncate the import line mid-typing.
		const auto line = client->posAfter( uri, "from uranite.io" );
		client->applyEdits( uri, { LspTestClient::ClientEdit{
			line.first, line.second, line.first, 34, "from uranite." } } );

		const auto position = client->posAfter( uri, "from uranite." );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		EXPECT_TRUE( hasItem( completion.items, "io" ) );
		EXPECT_TRUE( hasItem( completion.items, "collection" ) );
	}

	TEST_F( LspClientE2e, EmptyIndentedLines ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-emptylines.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"\tpublic function grow( self ) -> Void:\n"
			"\t\t\n"
			"\n"
			"public function main() -> I32:\n"
			"\t\n"
			"\treturn 0\n";
		client->open( uri, source );

		const CompletionResult methodBody = client->completion( uri, 6, 2 );
		ASSERT_TRUE( methodBody.ok );
		EXPECT_TRUE( hasItem( methodBody.items, "if" ) );
		EXPECT_TRUE( hasItem( methodBody.items, "return" ) );

		const CompletionResult functionBody = client->completion( uri, 9, 1 );
		ASSERT_TRUE( functionBody.ok );
		EXPECT_TRUE( hasItem( functionBody.items, "if" ) );
		EXPECT_TRUE( hasItem( functionBody.items, "return" ) );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientHover (blueprint section 3)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, HoverLocalVariable ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "user.origin", 2 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "user" ), std::string::npos );
		EXPECT_NE( hover.value.find( "variable " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Circle user" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "public variable" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "private variable" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "protect variable" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverParameter ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "a.x - b.x", 0 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "a" ), std::string::npos );
		EXPECT_NE( hover.value.find( "parameter " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Point a" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "public parameter" ), std::string::npos ) << hover.value;
		EXPECT_EQ( hover.value.find( "private parameter" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "protect parameter" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverFunctionSignature ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "distance( user", 2 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "distance" ), std::string::npos );
		EXPECT_NE( hover.value.find( "function " ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverMethodAndModifiers ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hovermethod.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Thing:\n"
			"\tpublic naked function raw( self ) -> I64:\n"
			"\t\t\"\"\"\n"
			"\t\tRaw hook without prologue.\n"
			"\t\t\"\"\"\n"
			"\t\treturn 1\n"
			"\n"
			"public function main() -> I32:\n"
			"\tThing thing = new Thing()\n"
			"\tI64 out = thing.raw()\n"
			"\treturn out\n";
		client->open( uri, source );

		// Hover directly on the method member of the call.
		const auto position = client->posOf( uri, "thing.raw", 7 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "raw" ), std::string::npos );
		EXPECT_NE( hover.value.find( "method " ), std::string::npos );
		// G12: declaration modifiers are surfaced in hover markdown.
		EXPECT_NE( hover.value.find( "naked" ), std::string::npos );
		// G13: the attached docstring is surfaced in hover markdown.
		EXPECT_NE( hover.value.find( "Raw hook without prologue" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverConstructorUsesConstructorKind ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "public function Circle(", 18 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "public constructor mypkg.geometry.Circle" ), std::string::npos );
		EXPECT_EQ( hover.value.find( "method " ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverConstructorPromotedParameterKeepsVisibility ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hover-promotion.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Box:\n"
			"\tpublic function Box( self, public I64 value ) -> Void:\n"
			"\t\tI64 copy = value\n"
			"\t\treturn\n"
			"\n"
			"public function main() -> Void:\n"
			"\tBox box = new Box( 1 )\n";
		client->open( uri, source );
		EXPECT_TRUE( client->diagnostics( uri ).empty() );

		const auto position = client->posOf( uri, "I64 copy = value", 13 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "public parameter I64 value" ), std::string::npos ) << hover.value;
	}

	TEST_F( LspClientE2e, HoverClass ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "Circle user", 4 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "class " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Circle" ), std::string::npos );
		EXPECT_NE( hover.value.find( "mypkg.geometry" ), std::string::npos );
		EXPECT_NE( hover.value.find( "### Extends\n- `" ), std::string::npos );
		EXPECT_NE( hover.value.find( "### Implements\n- `" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverStruct ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "new Point( 1, 2 )", 7 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "struct " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Point" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverEnumAndVariant ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto variant = client->posOf( uri, "unit RED", 5 );
		const HoverView variantHover = client->hover( uri, variant.first, variant.second );
		ASSERT_TRUE( variantHover.valid );
		EXPECT_NE( variantHover.value.find( "RED" ), std::string::npos );
		EXPECT_NE( variantHover.value.find( "enum variant " ), std::string::npos );

		const auto color = client->posOf( uri, "public enum Color", 12 );
		const HoverView colorHover = client->hover( uri, color.first, color.second );
		ASSERT_TRUE( colorHover.valid );
		EXPECT_NE( colorHover.value.find( "enum " ), std::string::npos );
		EXPECT_NE( colorHover.value.find( "Color" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverInterface ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "implements Drawable", 15 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "interface " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Drawable" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverTypeAlias ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "public type Scalar", 12 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "type " ), std::string::npos );
		EXPECT_NE( hover.value.find( "Scalar" ), std::string::npos ) << hover.value;
	}

	TEST_F( LspClientE2e, HoverConst ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "public const I64 MAX_POINTS", 17 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "const " ), std::string::npos );
		EXPECT_NE( hover.value.find( "public const I64 MAX_POINTS" ), std::string::npos ) << hover.value;
		EXPECT_EQ( hover.value.find( "const const" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverImportedStdlibSymbol ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hoverstdlib.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.collection.hash-map import HashMap\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMap<String, I64> map = new HashMap<String, I64>()\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "HashMap<String, I64> map", 4 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "class " ), std::string::npos );
		EXPECT_NE( hover.value.find( "HashMap" ), std::string::npos );
		EXPECT_NE( hover.value.find( "uranite" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverDocstringAttachment ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto circle = client->posOf( uri, "Circle user", 4 );
		const HoverView circleHover = client->hover( uri, circle.first, circle.second );
		ASSERT_TRUE( circleHover.valid );
		EXPECT_NE( circleHover.value.find( "A circle is a shape with a positive radius" ), std::string::npos );

		const auto distance = client->posOf( uri, "distance( user", 2 );
		const HoverView distanceHover = client->hover( uri, distance.first, distance.second );
		ASSERT_TRUE( distanceHover.valid );
		EXPECT_NE( distanceHover.value.find( "Squared distance between two points" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverWhitespaceReturnsNull ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const HoverView hover = client->hover( uri, 1, 0 );
		EXPECT_FALSE( hover.valid );
	}

	TEST_F( LspClientE2e, HoverKeywordReturnsNull ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "return 0", 3 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		EXPECT_FALSE( hover.valid );
	}

	TEST_F( LspClientE2e, HoverBrokenTokenReturnsNull ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hoverbroken.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function main() -> I32:\n"
			"\tI64 total = comput\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "comput", 3 );
		const HoverView hover = client->hover( uri, position.first, position.second );
		EXPECT_FALSE( hover.valid );
	}

	// ---------------------------------------------------------------------------
	// Suite: LspClientDefinition (blueprint section 3)
	// ---------------------------------------------------------------------------

	TEST_F( LspClientE2e, DefinitionLocalVariableExactRange ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "user.origin", 2 );
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		// Exact declared identifier token (compiler nameSource spans).
		EXPECT_EQ( definition.startLine, 11u );
		EXPECT_EQ( definition.startCol, 8u );
		EXPECT_EQ( definition.endLine, 11u );
		EXPECT_EQ( definition.endCol, 12u );
	}

	TEST_F( LspClientE2e, DefinitionParameter ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto usage = client->posOf( uri, "a.x - b.x", 0 );
		const LocationView definition = client->definition( uri, usage.first, usage.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		const auto signature = client->posOf( uri, "distance( Point a, Point b )", 0 );
		EXPECT_EQ( definition.startLine, signature.first );
	}

	TEST_F( LspClientE2e, DefinitionFunctionInSameFileExactRange ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto usage = client->posOf( uri, "= getUser()", 4 );
		const LocationView definition = client->definition( uri, usage.first, usage.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		const auto declaration = client->posOf( uri, "public function getUser", 0 );
		EXPECT_EQ( definition.startLine, declaration.first );
		EXPECT_EQ( definition.startCol, 16u );
		EXPECT_EQ( definition.endLine, declaration.first );
		EXPECT_EQ( definition.endCol, 23u );
	}

	TEST_F( LspClientE2e, DefinitionFieldAndMethod ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-deffield.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle, Point\n"
			"\n"
			"public function main() -> I32:\n"
			"\tCircle ring = new Circle( new Point( 0, 0 ), 2 )\n"
			"\tI64 peek = ring.radius\n"
			"\tring.describe()\n"
			"\treturn 0\n";
		client->open( uri, source );

		const std::string geometryUri = this->workspace.uri( "src/mypkg/geometry.urn" );

		const auto field = client->posOf( uri, "ring.radius", 8 );
		const HoverView fieldHover = client->hover( uri, field.first, field.second );
		ASSERT_TRUE( fieldHover.valid );
		EXPECT_NE( fieldHover.value.find( "radius" ), std::string::npos );
		EXPECT_NE( fieldHover.value.find( "property " ), std::string::npos );
		EXPECT_NE( fieldHover.value.find( "public property I64 radius" ), std::string::npos ) << fieldHover.value;

		const LocationView fieldDefinition = client->definition( uri, field.first, field.second );
		ASSERT_TRUE( fieldDefinition.valid );
		EXPECT_EQ( fieldDefinition.uri, geometryUri );
		std::size_t radiusLine = 0;
		{
			std::size_t found = std::string( geometrySource ).find( "public I64 radius" );
			for( std::size_t i = 0; i < found; i++ ) {
				if( geometrySource[ i ] == '\n' ) radiusLine++;
			}
		}
		EXPECT_EQ( fieldDefinition.startLine, radiusLine );
		EXPECT_EQ( fieldDefinition.startCol, 8u );
		EXPECT_EQ( fieldDefinition.endLine, radiusLine );
		EXPECT_EQ( fieldDefinition.endCol, 14u );

		const auto method = client->posOf( uri, "ring.describe", 8 );
		const HoverView methodHover = client->hover( uri, method.first, method.second );
		ASSERT_TRUE( methodHover.valid );
		EXPECT_NE( methodHover.value.find( "describe" ), std::string::npos );
		EXPECT_NE( methodHover.value.find( "method " ), std::string::npos );

		const LocationView methodDefinition = client->definition( uri, method.first, method.second );
		ASSERT_TRUE( methodDefinition.valid );
		EXPECT_EQ( methodDefinition.uri, geometryUri );
		std::size_t describeLine = 0;
		{
			std::size_t found = std::string( geometrySource ).find( "public override function describe" );
			for( std::size_t i = 0; i < found; i++ ) {
				if( geometrySource[ i ] == '\n' ) describeLine++;
			}
		}
		EXPECT_EQ( methodDefinition.startLine, describeLine );
		// The receiver-class preference lands on Circle's override, snapped to
		// the exact "describe" token.
		EXPECT_EQ( methodDefinition.startCol, 26u );
		EXPECT_EQ( methodDefinition.endLine, describeLine );
		EXPECT_EQ( methodDefinition.endCol, 34u );
	}

	TEST_F( LspClientE2e, DefinitionConstructorViaNew ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-defctor.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle, Point\n"
			"\n"
			"public function main() -> I32:\n"
			"\tCircle ring = new Circle( new Point( 0, 0 ), 2 )\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "new Circle( new Point", 7 );
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_NE( definition.uri.find( "src/mypkg/geometry.urn" ), std::string::npos );
		// "new Circle" resolves to the class declaration; the constructor is
		// found through the class (the compiler indexes both under the name).
		std::size_t classLine = 0;
		{
			std::size_t found = std::string( geometrySource ).find( "public class Circle extends" );
			for( std::size_t i = 0; i < found; i++ ) {
				if( geometrySource[ i ] == '\n' ) classLine++;
			}
		}
		EXPECT_EQ( definition.startLine, classLine );
	}

	TEST_F( LspClientE2e, DefinitionEnumVariant ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto position = client->posOf( uri, "unit RED", 5 );
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		const auto variant = client->posOf( uri, "unit RED", 5 );
		EXPECT_EQ( definition.startLine, variant.first );
		EXPECT_EQ( definition.startCol, 6u );
		EXPECT_EQ( definition.endLine, variant.first );
		EXPECT_GE( definition.endCol, 9u );
		EXPECT_LE( definition.endCol, 10u );
	}

	TEST_F( LspClientE2e, DefinitionInterfaceAndTraitMembers ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( uri, geometrySource );

		const auto interface = client->posOf( uri, "implements Drawable", 15 );
		const LocationView interfaceDefinition = client->definition( uri, interface.first, interface.second );
		ASSERT_TRUE( interfaceDefinition.valid );
		EXPECT_EQ( interfaceDefinition.uri, uri );
		const auto interfaceDecl = client->posOf( uri, "public interface Drawable", 0 );
		EXPECT_EQ( interfaceDefinition.startLine, interfaceDecl.first );

		const auto trait = client->posOf( uri, "implements Scalable", 15 );
		const LocationView traitDefinition = client->definition( uri, trait.first, trait.second );
		ASSERT_TRUE( traitDefinition.valid );
		EXPECT_EQ( traitDefinition.uri, uri );
		const auto traitDecl = client->posOf( uri, "public trait Scalable", 0 );
		EXPECT_EQ( traitDefinition.startLine, traitDecl.first );
	}

	TEST_F( LspClientE2e, DefinitionCrossFileSavedWorkspace ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string mainUri = this->workspace.uri( "src/mypkg/main.urn" );
		const std::string geometryUri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( mainUri, mainSource );

		const auto position = client->posOf( mainUri, "distance( user", 2 );
		const LocationView definition = client->definition( mainUri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, geometryUri );
		std::size_t distanceLine = 0;
		{
			std::size_t found = std::string( geometrySource ).find( "public function distance( Point a" );
			for( std::size_t i = 0; i < found; i++ ) {
				if( geometrySource[ i ] == '\n' ) distanceLine++;
			}
		}
		EXPECT_EQ( definition.startLine, distanceLine );
	}

	TEST_F( LspClientE2e, DefinitionCrossFileUnsavedOverlay ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string geometryUri = this->workspace.uri( "src/mypkg/geometry.urn" );
		const std::string mainUri = this->workspace.uri( "src/mypkg/main.urn" );

		client->open( geometryUri, geometrySource );
		const auto before = client->posOf( geometryUri, "function distance( Point", 9 );
		const LocationView beforeDefinition = client->definition( geometryUri, before.first, before.second );
		ASSERT_TRUE( beforeDefinition.valid );

		// Unsaved shift: the disk file keeps the old text while the overlay moves.
		client->applyEdits( geometryUri, { LspTestClient::ClientEdit{ 0, 0, 0, 0, "# shifted\n" } } );
		client->open( mainUri, mainSource );

		const auto usage = client->posOf( mainUri, "distance( user", 2 );
		const LocationView after = client->definition( mainUri, usage.first, usage.second );
		ASSERT_TRUE( after.valid );
		EXPECT_EQ( after.uri, geometryUri );
		EXPECT_EQ( after.startLine, beforeDefinition.startLine + 1 );
	}

	TEST_F( LspClientE2e, DefinitionStdlibSymbol ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-defstdlib.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.collection.hash-map import HashMap\n"
			"\n"
			"public function main() -> I32:\n"
			"\tHashMap<String, I64> map = new HashMap<String, I64>()\n"
			"\treturn 0\n";
		client->open( uri, source );

		const auto position = client->posOf( uri, "HashMap<String, I64> map", 4 );
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_NE( definition.uri.find( "collection/hash-map.urn" ), std::string::npos );
		EXPECT_GE( definition.startLine, 0u );
	}

	TEST_F( LspClientE2e, DefinitionEmojiLineUtf16ExactColumns ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		ASSERT_EQ( client->encoding(), "utf-16" );
		const std::string uri = this->workspace.uri( "src/mypkg/emoji.urn" );
		client->open( uri, emojiSource );

		const LocationView definition = client->definition( uri, 6, 24 );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		EXPECT_EQ( definition.startLine, 5u );
		EXPECT_EQ( definition.startCol, 8u );
		EXPECT_EQ( definition.endLine, 5u );
		EXPECT_EQ( definition.endCol, 14u );
	}

	TEST_F( LspClientE2e, DefinitionEmojiLineUtf8ExactColumns ) {
		std::unique_ptr<LspTestClient> client = this->neovim();
		ASSERT_EQ( client->encoding(), "utf-8" );
		const std::string uri = this->workspace.uri( "src/mypkg/emoji.urn" );
		client->open( uri, emojiSource );

		const LocationView definition = client->definition( uri, 6, 26 );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		EXPECT_EQ( definition.startLine, 5u );
		EXPECT_EQ( definition.startCol, 8u );
		EXPECT_EQ( definition.endLine, 5u );
		EXPECT_EQ( definition.endCol, 14u );
	}

	TEST_F( LspClientE2e, DefinitionSymlinkedUriConsistency ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "self/src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto position = client->posOf( uri, "distance( user", 2 );
		const LocationView definition = client->definition( uri, position.first, position.second );
		ASSERT_TRUE( definition.valid );
		// Locations come back on the canonical workspace path, never the
		// symlinked alias.
		EXPECT_NE( definition.uri.find( "src/mypkg/geometry.urn" ), std::string::npos );
		EXPECT_EQ( definition.uri.find( "/self/" ), std::string::npos );
	}

	TEST_F( LspClientE2e, DefinitionReturnsNullOnKeywordOrWhitespace ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const auto keyword = client->posOf( uri, "return 0", 3 );
		const LocationView keywordDefinition = client->definition( uri, keyword.first, keyword.second );
		EXPECT_FALSE( keywordDefinition.valid );

		const LocationView whitespaceDefinition = client->definition( uri, 1, 0 );
		EXPECT_FALSE( whitespaceDefinition.valid );
	}

	TEST_F( LspClientE2e, FromImportResolvesCapitalizedLayout ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-capitalized.urn";
		const std::string source = "package e2e\n\nfrom mypkg.services.handler import \n";
		client->open( uri, source );

		const auto position = client->posAfter( uri, "import " );
		const CompletionResult completion = client->completion( uri, position.first, position.second );
		ASSERT_TRUE( completion.ok );
		// The module lives at services/handler/Handler.urn: the capitalized
		// directory layout resolves exactly like Driver::resolveModulePath.
		EXPECT_TRUE( hasItem( completion.items, "Handler" ) );
	}

	TEST_F( LspClientE2e, MemberReferencesAndRenameAcrossFiles ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string mainUri = this->workspace.uri( "src/mypkg/main.urn" );
		const std::string geometryUri = this->workspace.uri( "src/mypkg/geometry.urn" );
		client->open( mainUri, mainSource );
		client->open( geometryUri, geometrySource );

		const auto usage = client->posOf( mainUri, "user.origin", 8 );
		const std::vector<LocationView> references = client->references( mainUri, usage.first, usage.second, true );
		ASSERT_FALSE( references.empty() );
		bool sawUsage = false;
		bool sawDeclaration = false;
		for( const LocationView& reference : references ) {
			if( reference.uri == mainUri ) sawUsage = true;
			if( reference.uri == geometryUri ) sawDeclaration = true;
		}
		EXPECT_TRUE( sawUsage );
		EXPECT_TRUE( sawDeclaration );

		const llvm::json::Object changes = client->rename( mainUri, usage.first, usage.second, "position" );
		const llvm::json::Array* mainEdits = changes.getArray( mainUri );
		ASSERT_NE( mainEdits, nullptr );
		EXPECT_FALSE( mainEdits->empty() );
		const llvm::json::Array* geometryEdits = changes.getArray( geometryUri );
		ASSERT_NE( geometryEdits, nullptr );
		EXPECT_FALSE( geometryEdits->empty() );
		for( const llvm::json::Value& edit : *geometryEdits ) {
			const llvm::json::Object* entry = edit.getAsObject();
			ASSERT_NE( entry, nullptr );
			const auto text = entry->getString( "newText" );
			ASSERT_TRUE( text.has_value() );
			EXPECT_EQ( text->str(), "position" );
		}
	}

	TEST_F( LspClientE2e, DeferBlockSymbolResolution ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-deferresolve.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public function poke( I64 value ) -> Void:\n"
			"\tpass\n"
			"\n"
			"public function cleanup( I64 value ) -> Void:\n"
			"\tdefer poke( value )\n"
			"\tdefer:\n"
			"\t\tvalue\n"
			"\treturn\n";
		client->open( uri, source );

		const auto body = client->posOf( uri, "\t\tvalue", 4 );
		const HoverView hover = client->hover( uri, body.first, body.second );
		ASSERT_TRUE( hover.valid );
		EXPECT_NE( hover.value.find( "value" ), std::string::npos );
		EXPECT_NE( hover.value.find( "parameter " ), std::string::npos );

		const LocationView definition = client->definition( uri, body.first, body.second );
		ASSERT_TRUE( definition.valid );
		EXPECT_EQ( definition.uri, uri );
		const auto signature = client->posOf( uri, "cleanup( I64 value )", 0 );
		EXPECT_EQ( definition.startLine, signature.first );

		const std::vector<LocationView> references = client->references( uri, body.first, body.second, true );
		EXPECT_GE( references.size(), 3u );

		const llvm::json::Object changes = client->rename( uri, body.first, body.second, "amount" );
		const llvm::json::Array* edits = changes.getArray( uri );
		ASSERT_NE( edits, nullptr );
		EXPECT_GE( edits->size(), 3u );
	}

	TEST_F( LspClientE2e, PostShutdownRequestsRejectedWithMinus32600 ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = this->workspace.uri( "src/mypkg/main.urn" );
		client->open( uri, mainSource );

		const HoverView before = client->hover( uri, client->posOf( uri, "Circle user", 4 ).first,
			client->posOf( uri, "Circle user", 4 ).second );
		EXPECT_TRUE( before.valid );

		const int shutdownId = client->rawId();
		client->request( shutdownId, "shutdown", "{}" );
		client->stepOnce();
		const std::optional<llvm::json::Value> shutdownResponse = client->takeResponse( shutdownId );
		ASSERT_TRUE( shutdownResponse.has_value() );

		// Every further request (except exit) is rejected with InvalidRequest.
		const int hoverId = client->rawId();
		client->request( hoverId, "textDocument/hover",
			fmt::format( R"({{"textDocument":{{"uri":"{}"}},"position":{{"line":11,"character":9}}}})", uri ) );
		client->stepOnce();
		const std::optional<llvm::json::Value> rejected = client->takeResponse( hoverId );
		ASSERT_TRUE( rejected.has_value() );
		const llvm::json::Object* object = rejected->getAsObject();
		ASSERT_NE( object, nullptr );
		const llvm::json::Object* error = object->getObject( "error" );
		ASSERT_NE( error, nullptr );
		EXPECT_EQ( error->getInteger( "code" ).value_or( 0 ), -32600 );

		// Notifications after shutdown are dropped without killing the server.
		client->sendNotification( "textDocument/didOpen", fmt::format(
			R"({{"textDocument":{{"uri":"file:///tmp/uranite-e2e-postshutdown.urn","languageId":"uranite","version":1,"text":"package e2e\n"}}}})" ) );
		client->stepOnce();

		EXPECT_FALSE( client->exit() );
	}

	TEST_F( LspClientE2e, HoverAndDefinitionOnImportStatements ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-importhover.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.collection import ArrayList, HashMap\n"
			"from uranite.io import {\n"
			"\tputs,\n"
			"\tinput,\n"
			"}\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( uri, source );

		// Hover on a package segment resolves the module.
		const auto pkg = client->posOf( uri, "from uranite.collection", 6 );
		const HoverView pkgHover = client->hover( uri, pkg.first, pkg.second );
		ASSERT_TRUE( pkgHover.valid );
		EXPECT_NE( pkgHover.value.find( "uranite" ), std::string::npos );
		EXPECT_NE( pkgHover.value.find( "module " ), std::string::npos );

		const auto sub = client->posOf( uri, "from uranite.collection", 13 );
		const HoverView subHover = client->hover( uri, sub.first, sub.second );
		ASSERT_TRUE( subHover.valid );
		EXPECT_NE( subHover.value.find( "collection" ), std::string::npos );

		// Hover on a single-line imported symbol.
		const auto sym = client->posOf( uri, "ArrayList", 4 );
		const HoverView symHover = client->hover( uri, sym.first, sym.second );
		ASSERT_TRUE( symHover.valid );
		EXPECT_NE( symHover.value.find( "class " ), std::string::npos );
		EXPECT_NE( symHover.value.find( "ArrayList" ), std::string::npos );

		// Hover on a multi-line brace-imported symbol.
		const auto braceSym = client->posOf( uri, "\tputs,", 2 );
		const HoverView braceHover = client->hover( uri, braceSym.first, braceSym.second );
		ASSERT_TRUE( braceHover.valid );
		EXPECT_NE( braceHover.value.find( "function " ), std::string::npos );
		EXPECT_NE( braceHover.value.find( "puts" ), std::string::npos );

		// Definition on a submodule segment jumps to the module file.
		const LocationView subDef = client->definition( uri, sub.first, sub.second );
		ASSERT_TRUE( subDef.valid );
		EXPECT_NE( subDef.uri.find( "collection" ), std::string::npos );

		// Definition on an imported symbol jumps to its declaration.
		const LocationView symDef = client->definition( uri, sym.first, sym.second );
		ASSERT_TRUE( symDef.valid );
		EXPECT_NE( symDef.uri.find( "array-list.urn" ), std::string::npos );

		const LocationView braceDef = client->definition( uri, braceSym.first, braceSym.second );
		ASSERT_TRUE( braceDef.valid );
		EXPECT_NE( braceDef.uri.find( "console.urn" ), std::string::npos );
	}

	TEST_F( LspClientE2e, ImportCompletionHoverDefinitionDirective3 ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-import-d3.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.collection import ArrayList, HashMap\n"
			"from uranite.functions.builtin import enumerate\n"
			"from uranite.testing import {\n"
			"\tassertBetween,\n"
			"\tassertTrue,\n"
			"}\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( uri, source );

		// Hover on package segment uranite and submodule collection, builtin, testing
		const auto urSeg = client->posOf( uri, "from uranite.collection", 6 );
		const HoverView urHover = client->hover( uri, urSeg.first, urSeg.second );
		ASSERT_TRUE( urHover.valid );
		EXPECT_NE( urHover.value.find( "uranite" ), std::string::npos );

		const auto colSeg = client->posOf( uri, "from uranite.collection", 13 );
		const HoverView colHover = client->hover( uri, colSeg.first, colSeg.second );
		ASSERT_TRUE( colHover.valid );
		EXPECT_NE( colHover.value.find( "collection" ), std::string::npos );

		const auto builtinSeg = client->posOf( uri, "from uranite.functions.builtin", 24 );
		const HoverView builtinHover = client->hover( uri, builtinSeg.first, builtinSeg.second );
		ASSERT_TRUE( builtinHover.valid );
		EXPECT_NE( builtinHover.value.find( "builtin" ), std::string::npos );

		const auto testingSeg = client->posOf( uri, "from uranite.testing", 13 );
		const HoverView testingHover = client->hover( uri, testingSeg.first, testingSeg.second );
		ASSERT_TRUE( testingHover.valid );
		EXPECT_NE( testingHover.value.find( "testing" ), std::string::npos );

		// Hover on imported symbols: HashMap, enumerate, assertBetween (brace)
		const auto hmPos = client->posOf( uri, "HashMap", 3 );
		const HoverView hmHover = client->hover( uri, hmPos.first, hmPos.second );
		ASSERT_TRUE( hmHover.valid );
		EXPECT_NE( hmHover.value.find( "HashMap" ), std::string::npos );

		const auto enumPos = client->posOf( uri, "enumerate", 4 );
		const HoverView enumHover = client->hover( uri, enumPos.first, enumPos.second );
		ASSERT_TRUE( enumHover.valid );
		EXPECT_NE( enumHover.value.find( "enumerate" ), std::string::npos );

		const auto abPos = client->posOf( uri, "\tassertBetween,", 2 );
		const HoverView abHover = client->hover( uri, abPos.first, abPos.second );
		ASSERT_TRUE( abHover.valid );
		EXPECT_NE( abHover.value.find( "assertBetween" ), std::string::npos );

		// Definition on submodule segments and imported symbols
		const LocationView colDef = client->definition( uri, colSeg.first, colSeg.second );
		ASSERT_TRUE( colDef.valid );
		EXPECT_NE( colDef.uri.find( "collection" ), std::string::npos );

		const LocationView hmDef = client->definition( uri, hmPos.first, hmPos.second );
		ASSERT_TRUE( hmDef.valid );

		const LocationView enumDef = client->definition( uri, enumPos.first, enumPos.second );
		ASSERT_TRUE( enumDef.valid );

		const LocationView abDef = client->definition( uri, abPos.first, abPos.second );
		ASSERT_TRUE( abDef.valid );
		EXPECT_NE( abDef.uri.find( "testing" ), std::string::npos );

		// Completion: from uranite.<cursor> (simulate by checking completions on a fresh buffer)
		const std::string cUri = "file:///tmp/uranite-e2e-import-d3c.urn";
		const std::string cSource =
			"package e2e\n"
			"\n"
			"from uranite.\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( cUri, cSource );
		const CompletionResult mods = client->completion( cUri, 2, 13 );
		bool hasCol = false;
		for( const CompletionItemView& item : mods.items ) if( item.label == "collection" ) hasCol = true;
		EXPECT_TRUE( hasCol );

		const std::string c2Uri = "file:///tmp/uranite-e2e-import-d3c2.urn";
		const std::string c2Source =
			"package e2e\n"
			"\n"
			"from uranite.collection import \n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( c2Uri, c2Source );
		const CompletionResult syms = client->completion( c2Uri, 2, 31 );
		bool hasAL = false;
		for( const CompletionItemView& item : syms.items ) if( item.label == "ArrayList" ) hasAL = true;
		EXPECT_TRUE( hasAL );
	}

	TEST_F( LspClientE2e, DiagnosticsOnImportStatements ) {
		std::unique_ptr<LspTestClient> client = this->vscode();

		// Zero diagnostics on a valid stdlib import (single line).
		const std::string validUri = "file:///tmp/uranite-e2e-diag-valid.urn";
		const std::string validSource =
			"package e2e\n"
			"\n"
			"from uranite.collection import ArrayList, Generator, HashMap, HashSet, Pair, Tuple\n"
			"from uranite.errors import Error, Throwable\n"
			"from uranite.functions.builtin import enumerate\n"
			"from uranite.io import getpass, input, puts, putserr\n"
			"from uranite.iterators import Iterable\n"
			"from uranite.language import Void\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( validUri, validSource );
		const auto validDiags = client->diagnostics( validUri );
		EXPECT_TRUE( validDiags.empty() ) << "valid imports produced " << validDiags.size() << " diagnostics";

		// Unresolved module -> error diagnostic.
		const std::string badModUri = "file:///tmp/uranite-e2e-diag-badmod.urn";
		const std::string badModSource =
			"package e2e\n"
			"\n"
			"from uranite.nonexistent import Foo\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( badModUri, badModSource );
		const auto badModDiags = client->diagnostics( badModUri );
		ASSERT_FALSE( badModDiags.empty() );
		ASSERT_FALSE( badModDiags.empty() );
		bool foundNoModule = false;
		for( const DiagnosticView& d : badModDiags ) {
			if( d.message.find( "no module named" ) != std::string::npos ) foundNoModule = true;
			EXPECT_EQ( d.severity, 1 );
			EXPECT_TRUE( d.startLine > 0 || d.startCol > 0 || d.endLine > 0 || d.endCol > 0 );
		}
		EXPECT_TRUE( foundNoModule );

		// Unresolved symbol -> error diagnostic.
		const std::string badSymUri = "file:///tmp/uranite-e2e-diag-badsym.urn";
		const std::string badSymSource =
			"package e2e\n"
			"\n"
			"from uranite.collection import MissingType\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( badSymUri, badSymSource );
		const auto badSymDiags = client->diagnostics( badSymUri );
		ASSERT_FALSE( badSymDiags.empty() );
		bool foundCannotImport = false;
		for( const DiagnosticView& d : badSymDiags ) {
			if( d.message.find( "cannot import name" ) != std::string::npos ) foundCannotImport = true;
			EXPECT_EQ( d.severity, 1 );
		}
		EXPECT_TRUE( foundCannotImport );

		// Multi-line brace import with a missing symbol.
		const std::string braceUri = "file:///tmp/uranite-e2e-diag-brace.urn";
		const std::string braceSource =
			"package e2e\n"
			"\n"
			"from uranite.testing import {\n"
			"\tassertTrue,\n"
			"\tmissingAssert,\n"
			"}\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( braceUri, braceSource );
		const auto braceDiags = client->diagnostics( braceUri );
		ASSERT_FALSE( braceDiags.empty() );
		bool foundMissingInBrace = false;
		for( const DiagnosticView& d : braceDiags ) {
			if( d.message.find( "cannot import name" ) != std::string::npos ) foundMissingInBrace = true;
		}
		EXPECT_TRUE( foundMissingInBrace );

		// Zero diagnostics on the multi-line brace import (valid).
		const std::string braceValidUri = "file:///tmp/uranite-e2e-diag-bracevalid.urn";
		const std::string braceValidSource =
			"package e2e\n"
			"\n"
			"from uranite.testing import {\n"
			"\tassertBetween,\n"
			"\tassertEqualF64,\n"
			"\tassertEqualI64,\n"
			"\tassertEqualStr,\n"
			"\tassertFalse,\n"
			"\tassertGreaterOrEqual,\n"
			"\tassertGreaterThan,\n"
			"\tassertLessOrEqual,\n"
			"\tassertLessThan,\n"
			"\tassertNotEqualI64,\n"
			"\tassertNotEqualStr,\n"
			"\tassertTrue,\n"
			"}\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn 0\n";
		client->open( braceValidUri, braceValidSource );
		const auto braceValidDiags = client->diagnostics( braceValidUri );
		EXPECT_TRUE( braceValidDiags.empty() ) << "valid brace imports produced " << braceValidDiags.size() << " diagnostics";
	}

	TEST_F( LspClientE2e, DiagnosticsUseDiagnosticSourceUri ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string modulePath = this->workspace.path( "src/mypkg/badimport.urn" );
		const std::string moduleUri = "file://" + modulePath;
		const std::string mainUri = this->workspace.uri( "src/mypkg/badimport-main.urn" );
		const std::string brokenModule =
			"package mypkg.badimport\n"
			"\n"
			"from uranite.nonexistent import Missing\n"
			"\n"
			"public function fresh() -> I32:\n"
			"\treturn 1\n";
		const std::string fixedModule =
			"package mypkg.badimport\n"
			"\n"
			"public function fresh() -> I32:\n"
			"\treturn 1\n";
		const std::string mainSource =
			"package mypkg\n"
			"\n"
			"from mypkg.badimport import fresh\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn fresh()\n";

		{
			std::ofstream file( modulePath );
			ASSERT_TRUE( file.is_open() );
			file << brokenModule;
		}
		client->open( mainUri, mainSource );

		const auto mainDiags = client->diagnostics( mainUri );
		for( const DiagnosticView& diagnostic : mainDiags ) {
			EXPECT_EQ( diagnostic.message.find( "uranite.nonexistent" ), std::string::npos );
		}

		const auto moduleDiags = client->diagnostics( moduleUri );
		ASSERT_FALSE( moduleDiags.empty() );
		bool foundImportedDiagnostic = false;
		for( const DiagnosticView& diagnostic : moduleDiags ) {
			if( diagnostic.message.find( "no module named" ) == std::string::npos ||
				diagnostic.message.find( "uranite.nonexistent" ) == std::string::npos ) {
				continue;
			}
			foundImportedDiagnostic = true;
			EXPECT_EQ( diagnostic.startLine, 2u );
		}
		EXPECT_TRUE( foundImportedDiagnostic );

		{
			std::ofstream file( modulePath );
			ASSERT_TRUE( file.is_open() );
			file << fixedModule;
		}
		client->sendNotification( "workspace/didChangeWatchedFiles", fmt::format(
			R"({{"changes":[{{"uri":"{}","type":2}}]}})", moduleUri ) );
		client->stepOnce();
		EXPECT_TRUE( client->diagnostics( mainUri ).empty() );
		EXPECT_TRUE( client->diagnostics( moduleUri ).empty() );
	}

	TEST_F( LspClientE2e, StdlibFunctionHoverAndDefinitionIgnoreInjectedAstSpans ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-stdlib-usage.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.io import puts\n"
			"from uranite.collection import ArrayList\n"
			"from uranite.functions.builtin import enumerate\n"
			"from uranite.testing import {\n"
			"\tassertBetween,\n"
			"}\n"
			"\n"
			"public function main() -> Void:\n"
			"\tArrayList<Int> items = [ 1, 2 ]\n"
			"\tputs( \"ready\" )\n"
			"\tfor Int index, Int value in enumerate<Int>( items ):\n"
			"\t\tputs( value )\n"
			"\tassertBetween( 1, 0, 2, \"range\" )\n";
		client->open( uri, source );
		EXPECT_TRUE( client->diagnostics( uri ).empty() );

		auto declarationLine = []( const std::string& path, const std::string& needle ) {
			std::ifstream file( path );
			std::string line;
			uint32_t lineNumber = 0;
			while( std::getline( file, line ) ) {
				if( line.find( needle ) != std::string::npos ) return std::make_pair( true, lineNumber );
				lineNumber++;
			}
			return std::make_pair( false, uint32_t{ 0 } );
		};

		const auto putsPos = client->posOf( uri, "puts( \"ready\"", 2 );
		const HoverView putsHover = client->hover( uri, putsPos.first, putsPos.second );
		ASSERT_TRUE( putsHover.valid );
		EXPECT_NE( putsHover.value.find( "function " ), std::string::npos );
		EXPECT_NE( putsHover.value.find( "puts" ), std::string::npos );
		EXPECT_NE( putsHover.value.find( "uranite.io.puts" ), std::string::npos ) << putsHover.value;
		EXPECT_NE( putsHover.value.find( "Write variadic object arguments" ), std::string::npos );
		EXPECT_EQ( putsHover.value.find( "uranite.language.string.String" ), std::string::npos );

		const LocationView putsDef = client->definition( uri, putsPos.first, putsPos.second );
		ASSERT_TRUE( putsDef.valid );
		EXPECT_NE( putsDef.uri.find( "stdlibs/io/console.urn" ), std::string::npos );
		const auto putsLine = declarationLine( std::string( URANITE_TEST_STDLIBS ) + "/io/console.urn", "public function puts(" );
		ASSERT_TRUE( putsLine.first );
		EXPECT_EQ( putsDef.startLine, putsLine.second );

		const auto enumeratePos = client->posOf( uri, "enumerate<Int>", 4 );
		const HoverView enumerateHover = client->hover( uri, enumeratePos.first, enumeratePos.second );
		ASSERT_TRUE( enumerateHover.valid );
		EXPECT_NE( enumerateHover.value.find( "function " ), std::string::npos );
		EXPECT_NE( enumerateHover.value.find( "enumerate" ), std::string::npos );
		EXPECT_NE( enumerateHover.value.find( "uranite.functions.builtin.enumerate" ), std::string::npos );		const LocationView enumerateDef = client->definition( uri, enumeratePos.first, enumeratePos.second );
		ASSERT_TRUE( enumerateDef.valid );
		EXPECT_NE( enumerateDef.uri.find( "stdlibs/functions/builtin.urn" ), std::string::npos );
		const auto enumerateLine = declarationLine( std::string( URANITE_TEST_STDLIBS ) + "/functions/builtin.urn", "public function enumerate<" );
		ASSERT_TRUE( enumerateLine.first );
		EXPECT_EQ( enumerateDef.startLine, enumerateLine.second );

		const auto assertPos = client->posOf( uri, "assertBetween", 2 );
		const HoverView assertHover = client->hover( uri, assertPos.first, assertPos.second );
		ASSERT_TRUE( assertHover.valid );
		EXPECT_NE( assertHover.value.find( "function " ), std::string::npos );
		EXPECT_NE( assertHover.value.find( "assertBetween" ), std::string::npos );
		EXPECT_NE( assertHover.value.find( "uranite.testing.assertBetween" ), std::string::npos );		EXPECT_NE( assertHover.value.find( "inclusive range" ), std::string::npos );
		const LocationView assertDef = client->definition( uri, assertPos.first, assertPos.second );
		ASSERT_TRUE( assertDef.valid );
		EXPECT_NE( assertDef.uri.find( "stdlibs/testing/assertions.urn" ), std::string::npos );
		const auto assertLine = declarationLine( std::string( URANITE_TEST_STDLIBS ) + "/testing/assertions.urn", "public function assertBetween(" );
		ASSERT_TRUE( assertLine.first );
		EXPECT_EQ( assertDef.startLine, assertLine.second );
	}

	TEST_F( LspClientE2e, EmptyLineCompletionIncludesImportedStdlibSymbolsOnce ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-stdlib-completion.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.io import puts\n"
			"from uranite.collection import ArrayList\n"
			"from uranite.functions.builtin import enumerate\n"
			"from uranite.testing.assertions import assertBetween\n"
			"\n"
			"public function main() -> Void:\n"
			"\tArrayList<Int> items = [ 1, 2 ]\n"
			"\tputs( \"ready\" )\n"
			"\t\n"
			"\tfor Int index, Int value in enumerate<Int>( items ):\n"
			"\t\tputs( value )\n"
			"\tassertBetween( 1, 0, 2, \"range\" )\n";
		client->open( uri, source );
		EXPECT_TRUE( client->diagnostics( uri ).empty() );

		const auto blank = client->posOf( uri, "\t\n\tfor Int index", 3 );
		const CompletionResult result = client->completion( uri, blank.first, blank.second );
		ASSERT_TRUE( result.ok );
		std::set<std::string> labels;
		for( const CompletionItemView& item : result.items ) {
			EXPECT_TRUE( labels.insert( item.label ).second ) << "duplicate completion: " << item.label;
		}
		for( const std::string& name : { "puts", "enumerate", "assertBetween" } ) {
			const CompletionItemView* item = findItem( result.items, name );
			ASSERT_NE( item, nullptr ) << "missing imported completion: " << name << " count=" << result.items.size();
			EXPECT_FALSE( item->detail.empty() );
			EXPECT_FALSE( item->documentation.empty() );
			EXPECT_FALSE( item->hasAdditionalEdits ) << name;
		}

		const auto existingIdentifier = client->posOf( uri, "puts( \"ready\"", 4 );
		const CompletionResult identifierResult = client->completion( uri, existingIdentifier.first, existingIdentifier.second );
		ASSERT_TRUE( identifierResult.ok );
		std::size_t putsCount = 0;
		for( const CompletionItemView& item : identifierResult.items ) {
			if( item.label == "puts" ) {
				putsCount++;
				EXPECT_FALSE( item.detail.empty() );
				EXPECT_FALSE( item.documentation.empty() );
			}
		}
		EXPECT_EQ( putsCount, std::size_t{ 1 } );
	}

	TEST_F( LspClientE2e, DefaultStdlibDiscoveryUsesUsrLocalLib ) {
		ASSERT_TRUE( std::filesystem::is_directory( "/usr/local/lib/uranite/stdlibs" ) );
		const std::filesystem::path previousDirectory = std::filesystem::current_path();
		std::filesystem::current_path( this->workspace.root() );
		std::unique_ptr<LspTestClient> client = this->neovimDefaultStdlib();
		std::filesystem::current_path( previousDirectory );
		const std::string uri = "file:///tmp/uranite-e2e-default-stdlib.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.\n"
			"\n"
			"public function main() -> Void:\n"
			"\tputs( \"ready\" )\n";
		client->open( uri, source );
		const CompletionResult result = client->completion( uri, 2, 13 );
		ASSERT_TRUE( result.ok );
		EXPECT_TRUE( hasItem( result.items, "collection" ) );
		EXPECT_TRUE( hasItem( result.items, "io" ) );
	}

	TEST_F( LspClientE2e, HoverFormatIdenticalBetweenImportAndUsage ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hover-format.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.collection import ArrayList\n"
			"from uranite.testing import {\n"
			"\tassertBetween,\n"
			"}\n"
			"\n"
			"public function main() -> Void:\n"
			"\tArrayList<String> list = new ArrayList<String>()\n"
			"\tlist.append( \"value\" )\n"
			"\tassertBetween( 1, 0, 2, \"range\" )\n";
		client->open( uri, source );
		EXPECT_TRUE( client->diagnostics( uri ).empty() );

		const auto arrayImport = client->posOf( uri, "from uranite.collection import ArrayList", 35 );
		const auto arrayUsage = client->posOf( uri, "ArrayList<String> list", 4 );
		const HoverView arrayImportHover = client->hover( uri, arrayImport.first, arrayImport.second );
		const HoverView arrayUsageHover = client->hover( uri, arrayUsage.first, arrayUsage.second );
		ASSERT_TRUE( arrayImportHover.valid );
		ASSERT_TRUE( arrayUsageHover.valid );
		EXPECT_EQ( arrayImportHover.value, arrayUsageHover.value );
		EXPECT_NE( arrayImportHover.value.find( "```uranite\npublic class uranite.collection.ArrayList<E>\n```" ), std::string::npos );
		EXPECT_NE( arrayImportHover.value.find( "### Implements\n" ), std::string::npos );
		EXPECT_NE( arrayImportHover.value.find( "MutableSequence" ), std::string::npos );
		EXPECT_NE( arrayImportHover.value.find( "Resizable array-backed list" ), std::string::npos );
		EXPECT_NE( arrayImportHover.value.find( "functional transformations" ), std::string::npos );

		const auto appendPos = client->posOf( uri, "list.append", 7 );
		const HoverView appendHover = client->hover( uri, appendPos.first, appendPos.second );
		ASSERT_TRUE( appendHover.valid );
		EXPECT_NE( appendHover.value.find( "method " ), std::string::npos );
		EXPECT_NE( appendHover.value.find( "### Parameters\n- `element`" ), std::string::npos );
		EXPECT_NE( appendHover.value.find( "### Returns\n- `uranite.collection.ArrayList<E>`:\n\t" ), std::string::npos );
		EXPECT_NE( appendHover.value.find( "### Complexity\n- **Space** `O(1)` amortized\n- **Time** `O(1)` amortized" ), std::string::npos );

		const auto assertImport = client->posOf( uri, "\tassertBetween,", 2 );
		const auto assertUsage = client->posOf( uri, "assertBetween", 2 );
		const HoverView assertImportHover = client->hover( uri, assertImport.first, assertImport.second );
		const HoverView assertUsageHover = client->hover( uri, assertUsage.first, assertUsage.second );
		ASSERT_TRUE( assertImportHover.valid );
		ASSERT_TRUE( assertUsageHover.valid );
		EXPECT_EQ( assertImportHover.value, assertUsageHover.value );
		EXPECT_NE( assertImportHover.value.find( "```uranite\npublic function uranite.testing.assertBetween\n```" ), std::string::npos );
		EXPECT_NE( assertImportHover.value.find( "### Parameters\n" ), std::string::npos );
		EXPECT_NE( assertImportHover.value.find( "### Raises\n- `" ), std::string::npos );
		EXPECT_NE( assertImportHover.value.find( "### Complexity\n- **Space** `O(1)`\n- **Time** `O(1)`" ), std::string::npos );
		EXPECT_NE( assertImportHover.value.find( "Assert that a value falls within an inclusive range" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverStructuredDocstringSections ) {
		const std::string moduleSource =
			"package mypkg.docs\n"
			"\n"
			"from uranite.errors.value import ValueError\n"
			"\n"
			"public function documented( String value ) -> I64 raises ValueError:\n"
			"\t\"\"\"\n"
			"\tParse a decimal value.\n"
			"\n"
			"\tParameters:\n"
			"\t\tvalue (String):\n"
			"\t\t\tText to parse.\n"
			"\n"
			"\tRaises:\n"
			"\t\tValueError:\n"
			"\t\t\tText is not decimal.\n"
			"\n"
			"\tReturns:\n"
			"\t\tI64:\n"
			"\t\t\tParsed number.\n"
			"\n"
			"\tComplexity:\n"
			"\t\tTime: O(n) scanning\n"
			"\t\tSpace: O(1) storage\n"
			"\n"
			"\tExamples:\n"
			"\t\t>>> documented( \"1\" )\n"
			"\t\t1\n"
			"\t\"\"\"\n"
			"\treturn 0\n";
		const std::string modulePath = this->workspace.path( "src/mypkg/docs.urn" );
		std::ofstream moduleFile( modulePath );
		ASSERT_TRUE( moduleFile.is_open() );
		moduleFile << moduleSource;
		moduleFile.close();

		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hover-sections.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.docs import documented\n"
			"\n"
			"public function main() -> Void:\n"
			"\tdocumented( \"1\" )\n"
			"\t\n";
		client->open( uri, source );

		const auto importPosition = client->posOf( uri, "from mypkg.docs import documented", 26 );
		const auto usagePosition = client->posOf( uri, "documented(", 2 );
		const HoverView importHover = client->hover( uri, importPosition.first, importPosition.second );
		const HoverView usageHover = client->hover( uri, usagePosition.first, usagePosition.second );
		ASSERT_TRUE( importHover.valid );
		ASSERT_TRUE( usageHover.valid );
		EXPECT_EQ( importHover.value, usageHover.value );
		const CompletionResult completions = client->completion( uri, 6, 1 );
		ASSERT_TRUE( completions.ok );
		const CompletionItemView* completion = findItem( completions.items, "documented" );
		ASSERT_NE( completion, nullptr );
		const llvm::json::Object resolved = client->resolve( *completion );
		const auto resolvedDocumentation = resolved.getString( "documentation" );
		ASSERT_TRUE( resolvedDocumentation.has_value() );
		EXPECT_EQ( resolvedDocumentation->str(), usageHover.value );
		EXPECT_NE( importHover.value.find( "```uranite\npublic function mypkg.docs.documented\n```" ), std::string::npos );
		EXPECT_EQ( importHover.value.find( "Descriptions" ), std::string::npos );
		EXPECT_EQ( importHover.value.find( " -> " ), std::string::npos );
		EXPECT_EQ( importHover.value.find( " raises " ), std::string::npos );
		EXPECT_EQ( importHover.value.find( "(`String`)" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Parameters\n- `value` Text to parse." ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Raises\n- `uranite.errors.value.ValueError`\n    Text is not decimal." ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Returns\n- `uranite.language.i64.I64`:\n\tParsed number." ), std::string::npos );
		EXPECT_NE( importHover.value.find( "Parse a decimal value." ), std::string::npos );
		EXPECT_LT( importHover.value.find( "Parse a decimal value." ), importHover.value.find( "### Complexity" ) );
		EXPECT_NE( importHover.value.find( "### Complexity\n- **Space** `O(1)` storage\n- **Time** `O(n)` scanning" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "Parse a decimal value." ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Examples\n```uranite\n>>> documented( \"1\" )\n1\n```" ), std::string::npos );
		EXPECT_EQ( importHover.value.find( "@param" ), std::string::npos );
		EXPECT_EQ( importHover.value.find( "@throws" ), std::string::npos );
		EXPECT_EQ( importHover.value.find( "@return" ), std::string::npos );
	}

	TEST_F( LspClientE2e, HoverEpollAddIncludesStructuredSections ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-hover-epoll.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from uranite.concurrent.async.epoll import epollAdd\n"
			"\n"
			"public function main() -> Void:\n"
			"\tepollAdd( 1, 2, 3 )\n";
		client->open( uri, source );
		EXPECT_TRUE( client->diagnostics( uri ).empty() );

		const auto importPosition = client->posOf( uri, "from uranite.concurrent.async.epoll import epollAdd", 45 );
		const auto usagePosition = client->posOf( uri, "epollAdd(", 2 );
		const HoverView importHover = client->hover( uri, importPosition.first, importPosition.second );
		const HoverView usageHover = client->hover( uri, usagePosition.first, usagePosition.second );
		ASSERT_TRUE( importHover.valid );
		ASSERT_TRUE( usageHover.valid );
		EXPECT_EQ( importHover.value, usageHover.value );
		EXPECT_NE( importHover.value.find( "```uranite\npublic function uranite.concurrent.async.epoll.epollAdd\n```" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Complexity\n- **Space** `O(1)`\n- **Time** `O(1)`" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Parameters\n- `epfd`" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "### Raises\n- `uranite.concurrent.async.errors.AsyncRuntimeError`" ), std::string::npos );
		EXPECT_NE( importHover.value.find( "Register a file descriptor with an epoll instance" ), std::string::npos );
	}

	TEST_F( LspClientE2e, MemberCompletionNeverLeaksAutoImports ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-member-no-import.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"public class Node:\n"
			"\tpublic I64 size = 0\n"
			"\n"
			"\tpublic function inspect( self ) -> Void:\n"
			"\t\tself.\n"
			"\n"
			"\tpublic function unknown( self ) -> Void:\n"
			"\t\tunknownObj.\n"
			"\n"
			"public function main() -> Void:\n"
			"\tNode node = new Node()\n"
			"\tnode.\n";
		client->open( uri, source );

		auto check = [ & ]( const std::string& needle ) {
			const auto position = client->posAfter( uri, needle );
			const CompletionResult result = client->completion( uri, position.first, position.second );
			EXPECT_TRUE( result.ok );
			for( const CompletionItemView& item : result.items ) {
				EXPECT_FALSE( item.hasAdditionalEdits ) << item.label;
			}
			EXPECT_FALSE( hasItem( result.items, "HashMap" ) );
			EXPECT_FALSE( hasItem( result.items, "Node" ) );
			return result;
		};

		const CompletionResult selfResult = check( "self." );
		EXPECT_TRUE( hasItem( selfResult.items, "size" ) );
		const CompletionResult nodeResult = check( "node." );
		EXPECT_TRUE( hasItem( nodeResult.items, "size" ) );
		check( "unknownObj." );
	}

	TEST_F( LspClientE2e, AutoImportAppliesCleanlyAcrossAllLayouts ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		auto applyLayout = [ & ]( const std::string& name, const std::string& source,
		                          const std::string& needle, uint32_t offset, const std::string& label ) {
			const std::string uri = "file:///tmp/uranite-e2e-autoimport-" + name + ".urn";
			client->open( uri, source );
			const auto position = client->posOf( uri, needle, offset );
			const CompletionResult result = client->completion( uri, position.first, position.second );
			EXPECT_TRUE( result.ok );
			const CompletionItemView* item = findItem( result.items, label );
			if( item == nullptr ) return false;
			EXPECT_TRUE( item->hasTextEdit );
			EXPECT_TRUE( item->hasAdditionalEdits );
			const llvm::json::Object resolved = client->resolve( *item );
			const llvm::json::Array* resolvedEdits = resolved.getArray( "additionalTextEdits" );
			EXPECT_EQ( resolvedEdits == nullptr ? 0U : resolvedEdits->size(), item->edits.size() );
			client->applyCompletionEdits( uri, *item );
			const std::vector<DiagnosticView> diagnostics = client->diagnostics( uri );
			EXPECT_TRUE( diagnostics.empty() ) << diagnostics.size();
			return diagnostics.empty();
		};

		EXPECT_TRUE( applyLayout( "header",
			"# header\n"
			"package e2e\n"
			"\n"
			"\"\"\"\n"
			"Module documentation.\n"
			"\"\"\"\n"
			"\n"
			"public function main() -> Void:\n"
			"\tHashMa\n",
			"HashMa", 3, "HashMap" ) );
		EXPECT_TRUE( applyLayout( "comma",
			"package e2e\n"
			"\n"
			"from uranite.io import puts, input\n"
			"\n"
			"public function main() -> Void:\n"
			"\tHashMa\n",
			"HashMa", 3, "HashMap" ) );
		EXPECT_TRUE( applyLayout( "brace",
			"package e2e\n"
			"\n"
			"from uranite.testing import { assertTrue }\n"
			"\n"
			"public function main() -> Void:\n"
			"\tassertBe\n",
			"assertBe", 3, "assertBetween" ) );
		EXPECT_TRUE( applyLayout( "multibrace",
			"package e2e\n"
			"\n"
			"from uranite.testing import {\n"
			"\tassertTrue,\n"
			"}\n"
			"\n"
			"public function main() -> Void:\n"
			"\tassertBe\n",
			"assertBe", 3, "assertBetween" ) );

		const std::string starUri = "file:///tmp/uranite-e2e-autoimport-star.urn";
		const std::string starSource =
			"package e2e\n"
			"\n"
			"from uranite.testing import *\n"
			"\n"
			"public function main() -> Void:\n"
			"\tassertBe\n";
		client->open( starUri, starSource );
		const auto starPosition = client->posOf( starUri, "assertBe", 3 );
		const CompletionResult starResult = client->completion( starUri, starPosition.first, starPosition.second );
		const CompletionItemView* starItem = findItem( starResult.items, "assertBetween" );
		ASSERT_NE( starItem, nullptr );
		EXPECT_FALSE( starItem->hasAdditionalEdits );
	}

	TEST_F( LspClientE2e, KeywordArgumentCompletionSuggestsParameterNames ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string uri = "file:///tmp/uranite-e2e-keyword-args.urn";
		const std::string source =
			"package e2e\n"
			"\n"
			"from mypkg.geometry import Circle, Point\n"
			"\n"
			"public function distance( I64 a, I64 b ) -> I64:\n"
			"\treturn a + b\n"
			"\n"
			"public class Circle:\n"
			"\tpublic function scale( self, I64 factor ) -> Void:\n"
			"\t\tpass\n"
			"\n"
			"public function main() -> Void:\n"
			"\tCircle circle = new Circle( new Point( 0, 0 ), 0 )\n"
			"\tdistance( 0 )\n"
			"\tcircle.scale( 0 )\n"
			"\tdistance( a = 1, b = 2 )\n";
		client->open( uri, source );

		const auto distancePosition = client->posOf( uri, "distance( 0 )", 10 );
		const CompletionResult distanceResult = client->completion( uri, distancePosition.first, distancePosition.second );
		EXPECT_TRUE( hasItem( distanceResult.items, "a = " ) );
		EXPECT_TRUE( hasItem( distanceResult.items, "b = " ) );

		const auto scalePosition = client->posOf( uri, "circle.scale( 0 )", 14 );
		const CompletionResult scaleResult = client->completion( uri, scalePosition.first, scalePosition.second );
		EXPECT_TRUE( hasItem( scaleResult.items, "factor = " ) );
		EXPECT_FALSE( hasItem( scaleResult.items, "self = " ) );

		const auto constructorPosition = client->posAfter( uri, "new Circle( new Point( 0, 0 ), " );
		const CompletionResult constructorResult = client->completion( uri, constructorPosition.first, constructorPosition.second );
		EXPECT_TRUE( hasItem( constructorResult.items, "radius = " ) );

		const auto suppliedPosition = client->posOf( uri, "distance( a = 1, b = 2 )", 17 );
		const CompletionResult suppliedResult = client->completion( uri, suppliedPosition.first, suppliedPosition.second );
		EXPECT_FALSE( hasItem( suppliedResult.items, "a = " ) );
		EXPECT_TRUE( hasItem( suppliedResult.items, "b = " ) );
	}

	TEST_F( LspClientE2e, DidChangeWatchedFilesRefreshesModuleCache ) {
		std::unique_ptr<LspTestClient> client = this->vscode();
		const std::string modulePath = this->workspace.path( "src/mypkg/newmod.urn" );
		const std::string moduleUri = "file://" + modulePath;
		const std::string mainUri = this->workspace.uri( "src/mypkg/watch-main.urn" );
		const std::string mainSource =
			"package e2e\n"
			"\n"
			"from mypkg.newmod import fresh\n"
			"\n"
			"public function main() -> I32:\n"
			"\treturn fresh()\n";
		client->open( mainUri, mainSource );
		ASSERT_FALSE( client->diagnostics( mainUri ).empty() );

		const std::string completionUri = "file:///tmp/uranite-e2e-watched-completion.urn";
		client->open( completionUri, "package e2e\n\nfrom mypkg.\n" );
		const auto modulePosition = client->posAfter( completionUri, "from mypkg." );
		EXPECT_FALSE( hasItem( client->completion( completionUri, modulePosition.first, modulePosition.second ).items, "newmod" ) );

		{
			std::ofstream file( modulePath );
			ASSERT_TRUE( file.is_open() );
			file << "package mypkg.newmod\n\npublic function fresh() -> I32:\n    return 1\n";
		}
		client->sendNotification( "workspace/didChangeWatchedFiles", fmt::format(
			R"({{"changes":[{{"uri":"{}","type":1}}]}})", moduleUri ) );
		client->stepOnce();
		EXPECT_TRUE( client->diagnostics( mainUri ).empty() );
		EXPECT_TRUE( hasItem( client->completion( completionUri, modulePosition.first, modulePosition.second ).items, "newmod" ) );

		{
			std::ofstream file( modulePath );
			ASSERT_TRUE( file.is_open() );
			file << "package mypkg.newmod\n\npublic function added() -> I32:\n    return 2\n";
		}
		client->sendNotification( "workspace/didChangeWatchedFiles", fmt::format(
			R"({{"changes":[{{"uri":"{}","type":2}}]}})", moduleUri ) );
		client->stepOnce();

		const std::string symbolUri = "file:///tmp/uranite-e2e-watched-symbol.urn";
		client->open( symbolUri, "package e2e\n\nfrom mypkg.newmod import \n" );
		const auto symbolPosition = client->posAfter( symbolUri, "import " );
		const CompletionResult symbolResult = client->completion( symbolUri, symbolPosition.first, symbolPosition.second );
		EXPECT_TRUE( hasItem( symbolResult.items, "added" ) );
		EXPECT_FALSE( hasItem( symbolResult.items, "fresh" ) );
		EXPECT_FALSE( client->diagnostics( mainUri ).empty() );

		{
			std::ofstream file( modulePath );
			ASSERT_TRUE( file.is_open() );
			file << "package mypkg.newmod\n\npublic function fresh() -> I32:\n    return 1\n";
		}
		client->sendNotification( "workspace/didChangeWatchedFiles", fmt::format(
			R"({{"changes":[{{"uri":"{}","type":2}}]}})", moduleUri ) );
		client->stepOnce();
		EXPECT_TRUE( client->diagnostics( mainUri ).empty() );
	}

} // namespace
