cmake_minimum_required(VERSION 3.15)

project(animus LANGUAGES C CXX)

# ============================================================================
# Options
# ============================================================================

option(ANIMUS_BUILD_TESTS "Build test executables" ON)
option(ANIMUS_USE_SYSTEM_DROGON "Use a preinstalled Drogon package" OFF)
option(ANIMUS_ADMIN_UI_EMBED "Embed built admin UI assets into animus binary" ON)
option(ANIMUS_ADMIN_UI_BUILD "Build admin UI during CMake build (requires npm)" OFF)

# ============================================================================
# Compiler Settings
# ============================================================================

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ============================================================================
# SDK (stable module ABI boundary)
# ============================================================================

add_library(animus_sdk INTERFACE)

target_include_directories(animus_sdk INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# ============================================================================
# Third-party Dependencies
# ============================================================================

if(ANIMUS_USE_SYSTEM_DROGON)
  find_package(Drogon CONFIG REQUIRED)
else()
  include(FetchContent)

  FetchContent_Declare(
    jsoncpp
    GIT_REPOSITORY https://github.com/open-source-parsers/jsoncpp.git
    GIT_TAG 1.9.6
    GIT_SHALLOW TRUE
  )
  set(JSONCPP_WITH_TESTS OFF CACHE BOOL "" FORCE)
  set(JSONCPP_WITH_POST_BUILD_UNITTEST OFF CACHE BOOL "" FORCE)
  set(JSONCPP_WITH_PKGCONFIG_SUPPORT OFF CACHE BOOL "" FORCE)
  set(BUILD_OBJECT_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(jsoncpp)

  # Drogon expects these names through FindJsoncpp.cmake.
  set(JSONCPP_INCLUDE_DIRS "${jsoncpp_SOURCE_DIR}/include" CACHE PATH "" FORCE)
  set(JSONCPP_LIBRARIES "jsoncpp_lib" CACHE STRING "" FORCE)

  set(BUILD_CTL OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_ORM OFF CACHE BOOL "" FORCE)
  set(BUILD_YAML_CONFIG OFF CACHE BOOL "" FORCE)
  set(USE_SUBMODULE ON CACHE BOOL "" FORCE)

  FetchContent_Declare(
    drogon
    GIT_REPOSITORY https://github.com/drogonframework/drogon.git
    GIT_TAG v1.9.12
    GIT_SHALLOW TRUE
    PATCH_COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/patch_drogon_ws.py ${CMAKE_BINARY_DIR}/_deps/drogon-src
  )
  FetchContent_MakeAvailable(drogon)

  # Lua 5.4 — embedded scripting runtime
  # Lua uses a manual Makefile-based build, so we compile it directly
  # as part of animus_kernel. FetchContent just downloads the source.
  # We exclude liolib.c (io library blocked in sandbox) but include loslib.c
  # (only os.time/date/difftime exposed via sandbox replacement).
  FetchContent_Declare(
    lua
    GIT_REPOSITORY https://github.com/lua/lua.git
    GIT_TAG v5.4.8
    GIT_SHALLOW TRUE
  )
  set(LUA_SRC_DIR "${lua_SOURCE_DIR}" CACHE PATH "Lua source directory" FORCE)
  FetchContent_MakeAvailable(lua)
endif()

# ============================================================================
# llama.cpp — for in-process embedding generation (Ticket 091)
# ============================================================================
option(ANIMUS_WITH_EMBEDDINGS "Enable llama.cpp for in-process embedding generation" ON)

if(ANIMUS_WITH_EMBEDDINGS)
  include(FetchContent)
  set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
  set(GGML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LLAMA_CURL OFF CACHE BOOL "" FORCE)
  set(GGML_ACCELERATE OFF CACHE BOOL "" FORCE)
  set(GGML_BLAS OFF CACHE BOOL "" FORCE)
  set(GGML_CUDA OFF CACHE BOOL "" FORCE)
  set(GGML_METAL OFF CACHE BOOL "" FORCE)
  set(GGML_VULKAN OFF CACHE BOOL "" FORCE)
  set(GGML_NATIVE ON CACHE BOOL "" FORCE)
  # Don't force BUILD_SHARED_LIBS globally — it breaks jsoncpp target resolution
  # ggml/llama handle their own build type internally

  FetchContent_Declare(
    llama_cpp
    GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
    GIT_TAG b9715
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(llama_cpp)

  # mtmd (multimodal) — local VLM engine for image description (#160).
  # Built straight from the fetched llama.cpp tree's tools/mtmd sources:
  # adding the upstream subdirectory would also create llama-mtmd-cli
  # (links llama-common, which is not built here), and flipping
  # LLAMA_BUILD_TOOLS would drag the entire tools tree into the default
  # target. The fetch tag is pinned (b9715), so GLOB stays deterministic.
  file(GLOB ANIMUS_MTMD_LIB_SOURCES ${llama_cpp_SOURCE_DIR}/tools/mtmd/*.cpp)
  list(REMOVE_ITEM ANIMUS_MTMD_LIB_SOURCES
    ${llama_cpp_SOURCE_DIR}/tools/mtmd/mtmd-cli.cpp
    ${llama_cpp_SOURCE_DIR}/tools/mtmd/deprecation-warning.cpp)
  file(GLOB ANIMUS_MTMD_MODEL_SOURCES ${llama_cpp_SOURCE_DIR}/tools/mtmd/models/*.cpp)
  add_library(animus_mtmd STATIC ${ANIMUS_MTMD_LIB_SOURCES} ${ANIMUS_MTMD_MODEL_SOURCES})
  # Linked into the shared libanimus_kernel — objects must be PIC.
  set_target_properties(animus_mtmd PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(animus_mtmd PUBLIC ${llama_cpp_SOURCE_DIR}/tools/mtmd)
  target_include_directories(animus_mtmd PRIVATE
    ${llama_cpp_SOURCE_DIR}
    ${llama_cpp_SOURCE_DIR}/vendor)
  target_link_libraries(animus_mtmd PUBLIC ggml llama)
  find_package(Threads REQUIRED)
  target_link_libraries(animus_mtmd PRIVATE Threads::Threads)
  target_compile_features(animus_mtmd PRIVATE cxx_std_17)
  # stb_image/miniaudio warnings (mirrors upstream mtmd compile options)
  if(NOT MSVC)
    target_compile_options(animus_mtmd PRIVATE -Wno-cast-qual)
  endif()

  set(ANIMUS_EMBEDDING_LIBS llama ggml animus_mtmd)
  set(ANIMUS_HAS_EMBEDDINGS TRUE)
else()
  set(ANIMUS_EMBEDDING_LIBS)
  set(ANIMUS_HAS_EMBEDDINGS FALSE)
endif()

set(ANIMUS_DROGON_TARGET "")
if(TARGET Drogon::Drogon)
  set(ANIMUS_DROGON_TARGET Drogon::Drogon)
elseif(TARGET drogon)
  set(ANIMUS_DROGON_TARGET drogon)
elseif(TARGET drogon::drogon)
  set(ANIMUS_DROGON_TARGET drogon::drogon)
endif()

if(ANIMUS_DROGON_TARGET STREQUAL "")
  message(FATAL_ERROR "Could not resolve Drogon CMake target name.")
endif()

# ============================================================================
# Calls lane (Tier 1) — WebRTC media, Opus codec, WebRTC VAD
# ============================================================================
# docs/design/calls-tier1.md, ticket sketch #1: dependencies land first,
# the adapter follows. Signaling rides drogon's WebSocketClient, so
# libdatachannel's own WebSocket stays off. Its SCTP (data channels)
# cannot be left out: v0.24.6's CMake has no such option (the NO_SCTP
# once set here was read by nothing). Since #338 the publisher carries
# a data channel, so that its offer has a data section; the lane still
# sends audio media only (DTLS-SRTP + ICE via libnice), nothing on the
# channel. libdatachannel
# uses the OpenSSL backend (already a kernel dependency; no second TLS
# stack). fvad is the standalone extraction of the WebRTC C VAD whose
# behavior the Phase 0 leg-3 reference validated (aggressiveness 2 default).
# ARM note: fvad's extracted subset is plain C (no NEON sources); opus
# intrinsics and libjuice build on armhf — no cross-build blocker known.

option(ANIMUS_WITH_CALLS "Enable calls-lane dependencies (libdatachannel, opus, libfvad)" ON)

if(ANIMUS_WITH_CALLS)
  include(FetchContent)

  set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
  set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
  set(NO_TESTS ON CACHE BOOL "" FORCE)
  # ICE via libnice, not libjuice: the steadyfort media leg needs
  # TURN-over-TCP — the Swarm's UDP ingress NAT drops relayed return
  # traffic from non-allocation addresses, and libjuice cannot do TCP
  # relays (live-gate runs 11-12, Nov 23 2026). libnice requires system
  # libnice-dev (glib/gnutls), unlike the vendored libjuice.
  set(USE_NICE ON CACHE BOOL "" FORCE)
  FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.24.6
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(libdatachannel)

  set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
  set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(opus)

  # Upstream has no usable release tag on the current layout; pin the
  # master commit (project version 1.0.1 on that tree).
  FetchContent_Declare(
    fvad
    GIT_REPOSITORY https://github.com/dpirch/libfvad.git
    GIT_TAG 532ab666c20d3cfda38bca63abbb0f152706c369
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(fvad)
endif()

if(ANIMUS_WITH_CALLS)
  set(ANIMUS_CALLS_SOURCES
    src/kernel/calls/SignalingClient.cpp
    src/kernel/channel/CallAdapter.cpp
    src/kernel/calls/AudioInPipeline.cpp
    src/kernel/calls/AudioOutPipeline.cpp
  )
else()
  set(ANIMUS_CALLS_SOURCES "")
endif()

# ============================================================================
# Admin UI Embedding
# ============================================================================

set(ANIMUS_ADMIN_UI_RESOURCE_SOURCE
  "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/admin/AdminUiResourcesStub.cpp"
)

if(ANIMUS_ADMIN_UI_EMBED)
  set(ANIMUS_ADMIN_UI_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/admin-ui/dist")
  set(ANIMUS_ADMIN_UI_EMBED_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/AdminUiEmbeddedResources.cpp")

  if(ANIMUS_ADMIN_UI_BUILD)
    find_program(ANIMUS_NPM_EXECUTABLE npm REQUIRED)
    add_custom_command(
      OUTPUT "${ANIMUS_ADMIN_UI_DIST_DIR}/index.html"
      COMMAND "${ANIMUS_NPM_EXECUTABLE}" install
      COMMAND "${ANIMUS_NPM_EXECUTABLE}" run build
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/admin-ui"
      COMMENT "Building admin UI (npm run build)"
      VERBATIM
    )
    set(ANIMUS_ADMIN_UI_BUILD_OUTPUT "${ANIMUS_ADMIN_UI_DIST_DIR}/index.html")
  else()
    set(ANIMUS_ADMIN_UI_BUILD_OUTPUT "")
  endif()

  add_custom_command(
    OUTPUT "${ANIMUS_ADMIN_UI_EMBED_CPP}"
    COMMAND
      ${CMAKE_COMMAND}
      -DINPUT_DIR=${ANIMUS_ADMIN_UI_DIST_DIR}
      -DOUTPUT_CPP=${ANIMUS_ADMIN_UI_EMBED_CPP}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedAdminUi.cmake"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedAdminUi.cmake"
      "${ANIMUS_ADMIN_UI_BUILD_OUTPUT}"
    COMMENT "Embedding admin UI assets into C++ source"
    VERBATIM
  )

  set(ANIMUS_ADMIN_UI_RESOURCE_SOURCE "${ANIMUS_ADMIN_UI_EMBED_CPP}")
endif()

# ============================================================================
# Template Embedding
# ============================================================================

option(ANIMUS_TEMPLATES_EMBED "Embed template files into animus binary" ON)

set(ANIMUS_TEMPLATES_RESOURCE_SOURCE
  "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/admin/TemplateResourcesStub.cpp"
)

if(ANIMUS_TEMPLATES_EMBED)
  set(ANIMUS_TEMPLATES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/templates")
  set(ANIMUS_TEMPLATES_EMBED_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/TemplateEmbeddedResources.cpp")

  add_custom_command(
    OUTPUT "${ANIMUS_TEMPLATES_EMBED_CPP}"
    COMMAND
      ${CMAKE_COMMAND}
      -DINPUT_DIR=${ANIMUS_TEMPLATES_DIR}
      -DOUTPUT_CPP=${ANIMUS_TEMPLATES_EMBED_CPP}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedTemplates.cmake"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedTemplates.cmake"
    COMMENT "Embedding template files into C++ source"
    VERBATIM
  )

  set(ANIMUS_TEMPLATES_RESOURCE_SOURCE "${ANIMUS_TEMPLATES_EMBED_CPP}")
endif()

# ============================================================================
# Lua 5.4 (compiled directly, not via CMake)
# ============================================================================

if(NOT ANIMUS_USE_SYSTEM_DROGON)
  # Lua sources from FetchContent
  # All Lua sources included. Sandbox is enforced at runtime by LuaState::SetupSandbox()
  # which removes io, os.execute, dofile, loadfile, require, debug, and load.
  set(LUA_SOURCES
    ${lua_SOURCE_DIR}/lapi.c
    ${lua_SOURCE_DIR}/lauxlib.c
    ${lua_SOURCE_DIR}/lbaselib.c
    ${lua_SOURCE_DIR}/lcode.c
    ${lua_SOURCE_DIR}/lcorolib.c
    ${lua_SOURCE_DIR}/lctype.c
    ${lua_SOURCE_DIR}/ldblib.c
    ${lua_SOURCE_DIR}/ldebug.c
    ${lua_SOURCE_DIR}/ldo.c
    ${lua_SOURCE_DIR}/ldump.c
    ${lua_SOURCE_DIR}/lfunc.c
    ${lua_SOURCE_DIR}/lgc.c
    ${lua_SOURCE_DIR}/linit.c
    ${lua_SOURCE_DIR}/liolib.c
    ${lua_SOURCE_DIR}/llex.c
    ${lua_SOURCE_DIR}/lmathlib.c
    ${lua_SOURCE_DIR}/lmem.c
    ${lua_SOURCE_DIR}/loadlib.c
    ${lua_SOURCE_DIR}/lobject.c
    ${lua_SOURCE_DIR}/lopcodes.c
    ${lua_SOURCE_DIR}/loslib.c
    ${lua_SOURCE_DIR}/lparser.c
    ${lua_SOURCE_DIR}/lstate.c
    ${lua_SOURCE_DIR}/lstring.c
    ${lua_SOURCE_DIR}/lstrlib.c
    ${lua_SOURCE_DIR}/ltable.c
    ${lua_SOURCE_DIR}/ltablib.c
    ${lua_SOURCE_DIR}/ltm.c
    ${lua_SOURCE_DIR}/lundump.c
    ${lua_SOURCE_DIR}/lutf8lib.c
    ${lua_SOURCE_DIR}/lvm.c
    ${lua_SOURCE_DIR}/lzio.c
  )

  add_library(lua54 STATIC ${LUA_SOURCES})
  target_include_directories(lua54 PUBLIC ${lua_SOURCE_DIR})
  target_compile_definitions(lua54 PRIVATE LUA_COMPAT_5_3)
  # Lua is C, not C++. Compile as C even though project is C++.
  set_target_properties(lua54 PROPERTIES LINKER_LANGUAGE C)
  target_compile_options(lua54 PRIVATE -w)  # suppress Lua warnings
  set_property(TARGET lua54 PROPERTY POSITION_INDEPENDENT_CODE ON)
endif()

# ============================================================================
# Core Library
# ============================================================================

add_library(animus_kernel
  ${ANIMUS_ADMIN_UI_RESOURCE_SOURCE}
  ${ANIMUS_TEMPLATES_RESOURCE_SOURCE}
  ${ANIMUS_CALLS_SOURCES}
  src/core/Jobs.cpp
  src/kernel/admin/AdminServer.cpp
  src/kernel/admin/AdminServerRoutes.cpp
  src/kernel/admin/AdminServerWebSockets.cpp
  src/kernel/admin/AgentManager.cpp
  src/kernel/admin/ChatSessionService.cpp
  src/kernel/admin/ConstitutionManager.cpp
  src/kernel/admin/InterfaceManager.cpp
  src/kernel/admin/MemoryManager.cpp
  src/kernel/admin/ObservationStreamHub.cpp
  src/kernel/admin/OAuthManager.cpp
  src/kernel/admin/ProviderManager.cpp
  src/kernel/admin/DiaryManager.cpp
  src/kernel/admin/AiDiaryFormat.cpp
  src/kernel/interfaces/IrcInterface.cpp
  src/kernel/AgentKernel.cpp
  src/kernel/AgentArchive.cpp
  src/kernel/ActiveLoop.cpp
  src/kernel/ActiveRuntime.cpp
  src/kernel/data/SqliteDataStore.cpp
  src/kernel/data/PgDataStore.cpp  # always compiled (unconditional include)
  src/kernel/data/SchemaHelpers.cpp
  src/kernel/data/DatabaseConfig.cpp
  src/kernel/memory/MemoryStore.cpp
  src/kernel/memory/EmbeddingSweep.cpp
  src/kernel/memory/MemoryFileStore.cpp
  src/kernel/tools/NodeTool.cpp
  src/kernel/NodeManager.cpp
  src/kernel/NodeDaemon.cpp
  src/kernel/CortexManager.cpp
  src/kernel/tools/CortexTool.cpp
  src/kernel/EmbeddingService.cpp
  src/kernel/memory/MemorySearch.cpp
  src/kernel/ontology/OntologyStore.cpp
  src/kernel/agent/AgentStore.cpp
  src/kernel/module/DynamicLibrary.cpp
  src/kernel/module/ModuleLoader.cpp
  src/kernel/module/ModuleManager.cpp
  src/kernel/session/ConversationCompactor.cpp
  src/kernel/session/InMemorySessionStore.cpp
  src/kernel/session/SqliteSessionStore.cpp
  src/kernel/session/SessionNotesStore.cpp
  src/kernel/session/ChannelContextStore.cpp
  src/kernel/session/SessionReportStore.cpp
  src/kernel/session/SessionTagsStore.cpp
  src/kernel/agent/AgendaStore.cpp
  src/kernel/session/DefaultSessionRouter.cpp
  src/kernel/session/SessionRoutingRule.cpp
  src/kernel/session/Session.cpp
  src/kernel/session/SessionManager.cpp
  src/kernel/chain/PromptAssembler.cpp
  src/kernel/chain/ToolCallSanitizer.cpp
  src/kernel/chain/ChainRunner.cpp
  src/kernel/chain/ToolSchemaService.cpp
  src/kernel/chain/ToolExecutionService.cpp
  src/kernel/ChannelAdapterFactory.cpp
  src/kernel/ChannelDispatch.cpp
  src/kernel/channel/PollerAdapterBase.cpp
  src/kernel/channel/ConnectionSupervisor.cpp
  src/kernel/channel/IrcAdapter.cpp
  src/kernel/channel/TelegramAdapter.cpp
  src/kernel/channel/VkAdapter.cpp
  src/kernel/channel/RemainingAdapters.cpp
  src/kernel/api/ApiPackageStore.cpp
  src/kernel/api/ApiRuntime.cpp
  src/kernel/api/ManifestV1.cpp
  src/kernel/api/RegistryClient.cpp
  src/kernel/NodeIdentity.cpp
  src/kernel/FederationKeys.cpp
  src/kernel/api/SecretsVault.cpp
  src/kernel/api/ApiConnectionManager.cpp
  src/kernel/PromptLogStore.cpp
  src/kernel/auth/AuthStore.cpp
 src/kernel/auth/AuthManager.cpp
  src/kernel/diffusion/DiffusionStore.cpp
  src/kernel/diffusion/GetImgProvider.cpp
  src/kernel/diffusion/StabilityProvider.cpp
  src/kernel/tools/MultipartFormData.cpp
  src/kernel/tools/DescribeTool.cpp
  src/kernel/tools/DiffusionTool.cpp
  src/kernel/attachment/AttachmentStore.cpp
  src/kernel/attachment/MediaVault.cpp
  src/kernel/describe/DescribeService.cpp
  src/kernel/describe/LocalVlmEngine.cpp
  src/kernel/describe/CloudVlmEngine.cpp
  src/kernel/tools/StbImageImpl.cpp
  src/kernel/tools/AttachmentTool.cpp
  src/kernel/sop/SopStore.cpp
  src/kernel/tools/SopTool.cpp
 src/kernel/chain/CompactionService.cpp
  src/kernel/chain/CompactionSummaryGenerator.cpp
  src/kernel/tools/ToolRegistry.cpp
  src/kernel/tools/HttpClient.cpp
  src/kernel/tools/FileTool.cpp
  src/kernel/tools/ShellExecTool.cpp
  src/kernel/tools/HttpTool.cpp
  src/kernel/tools/ApiTool.cpp
  src/kernel/tools/WebFetchTool.cpp
  src/kernel/tools/StoredLinksTool.cpp
  src/kernel/tools/RssTool.cpp
  src/kernel/tools/WebSearchTool.cpp
  src/kernel/tools/ConsolidationTool.cpp
  src/kernel/tools/DiaryTool.cpp
  src/kernel/tools/AgentTool.cpp
  src/kernel/tools/ProjectTool.cpp
  src/kernel/tools/GallivantingTool.cpp
  src/kernel/tools/MemoryTool.cpp
  src/kernel/tools/ScheduleTool.cpp
  src/kernel/tools/SessionsTool.cpp
  src/kernel/tools/AgendaTool.cpp
  src/kernel/tools/CompositeTool.cpp
  src/kernel/tools/ChannelsTool.cpp
  src/kernel/tools/LuaTool.cpp
  src/kernel/tools/DiceTool.cpp
  src/kernel/tools/CalculatorTool.cpp
  src/kernel/tools/ToolsTool.cpp
  src/kernel/tools/ImageTool.cpp
  src/kernel/email/EmailTool.cpp
  src/kernel/scheduler/ScheduleStore.cpp
  src/kernel/scheduler/Scheduler.cpp
  src/kernel/scheduler/TaskRunStore.cpp
  src/kernel/scheduler/ScheduleLeaseStore.cpp
  src/kernel/data/IdRanges.cpp
  src/kernel/data/SyncStore.cpp
  src/kernel/PeerSyncService.cpp
  src/kernel/social/TelegramBotApi.cpp
  src/kernel/ChannelManager.cpp
  src/kernel/MessageQueue.cpp
            src/kernel/DiscordGatewayLoop.cpp
            src/kernel/whatsapp/WABinary.cpp
            src/kernel/whatsapp/WhatsAppCryptoHelpers.cpp
            src/kernel/whatsapp/WhatsAppMessageHandler.cpp
            src/kernel/whatsapp/WhatsAppNoise.cpp
            src/kernel/whatsapp/WhatsAppTransport.cpp
            src/kernel/whatsapp/WhatsAppVersionResolver.cpp
            src/kernel/WhatsAppGatewayLoop.cpp
            src/kernel/signal/SignalTypes.cpp
            src/kernel/signal/InMemorySignalStore.cpp
            src/kernel/signal/FileSignalStore.cpp
            src/kernel/signal/SignalCrypto.cpp
            src/kernel/signal/SignalSessionManager.cpp
            src/kernel/signal/DoubleRatchet.cpp
  src/kernel/consolidation/ConsolidationStore.cpp
  src/kernel/gallivanting/GallivantingStore.cpp
  src/kernel/consolidation/ConsolidationPipeline.cpp
  src/kernel/context/ContextProviderRegistry.cpp
  src/kernel/context/IdentityProvider.cpp
  src/kernel/context/SessionNotesProvider.cpp
  src/kernel/context/ChannelContextProvider.cpp
  src/kernel/context/SessionReportProvider.cpp
  src/kernel/context/ActiveMemoryProvider.cpp
            src/kernel/context/ChannelContextProvider.cpp
  src/kernel/context/RuntimeEnvironmentProvider.cpp
  src/kernel/context/TemporalContextProvider.cpp
  src/kernel/lua/LuaState.cpp
  src/kernel/lua/LuaToolHandler.cpp
  src/kernel/lua/HttpUpload.cpp
  src/kernel/lua/ScriptStore.cpp
  src/kernel/lua/FilesystemScriptLoader.cpp
  src/kernel/lua/SharedScriptHealer.cpp
  src/kernel/AgentConfigStore.cpp
  src/kernel/llm/CohereToolCallAccumulator.cpp
  src/kernel/llm/SSEToolCallAccumulator.cpp
  src/kernel/ProviderThrottle.cpp
  src/kernel/llm/LLMProviderBase.cpp
  src/kernel/llm/LLMProviderRegistry.cpp
  src/kernel/llm/OpenAIProvider.cpp
  src/kernel/llm/OpenAICodexProvider.cpp
  src/kernel/llm/OpenAICompat.cpp
  src/kernel/llm/ZaiProvider.cpp
  src/kernel/llm/AlibabaProvider.cpp
  src/kernel/llm/DeepSeekProvider.cpp
  src/kernel/llm/OpenRouterProvider.cpp
  src/kernel/llm/OllamaProvider.cpp
  src/kernel/llm/CohereProvider.cpp
)

target_include_directories(animus_kernel PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${JSONCPP_INCLUDE_DIRS}
  # vendor (stb) is part of the public header surface: ImageResize.h
  # includes stb headers directly, so consumers need this path too.
  ${CMAKE_CURRENT_SOURCE_DIR}/vendor
)

target_include_directories(animus_kernel PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_BINARY_DIR}/generated
)

target_link_libraries(animus_kernel PUBLIC animus_sdk jsoncpp_lib)
target_link_libraries(animus_kernel PRIVATE ${ANIMUS_DROGON_TARGET})

# Calls lane (#336): CallAdapter + its ChannelAdapters.h guard ride this
# PUBLIC define — test targets including the header see the same surface
# as the kernel build (option ANIMUS_WITH_CALLS).
if(ANIMUS_WITH_CALLS)
  target_compile_definitions(animus_kernel PUBLIC ANIMUS_WITH_CALLS)
  # #337 media wiring: CallAdapter uses libdatachannel (peer connections,
  # tracks), opus (decode), fvad (VAD seam impl).
  target_link_libraries(animus_kernel PRIVATE datachannel opus fvad)
endif()

# Live signaling probe (tools/calls_probe.cpp) — operational gate tool,
# not a test suite: drives the kernel's SignalingClient against a real
# standalone-signaling server (#335 live solo-join + mid-connection
# resume). Secrets arrive via --secret-file / env, never argv. Links the
# protocol layer directly (drogon/jsoncpp/OpenSSL); no kernel-lib link.
if(ANIMUS_WITH_CALLS)
  find_package(OpenSSL REQUIRED)
  add_executable(animus_calls_probe
    tools/calls_probe.cpp
    src/kernel/calls/SignalingClient.cpp
  )
  target_link_libraries(animus_calls_probe PRIVATE
    jsoncpp_lib OpenSSL::Crypto ${ANIMUS_DROGON_TARGET})
  target_include_directories(animus_calls_probe PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${JSONCPP_INCLUDE_DIRS}
  )
  set_target_properties(animus_calls_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
  )

  # #336/#337 live media gate (tools/calls_media_probe.cpp): drives the
  # FULL CallAdapter — OCS seat auth, REST pre-join, signaling, per-
  # publisher WebRTC, Opus decode, VAD, STT, utterance dispatch — against
  # a real deployment. Acceptance: speaker-attributed utterance events
  # while a human speaks on the other seat. Config (secrets) via
  # --config file, never argv. Unlike calls_probe (protocol-layer only),
  # links the kernel library.
  add_executable(animus_calls_media_probe
    tools/calls_media_probe.cpp
  )
  target_link_libraries(animus_calls_media_probe PRIVATE
    animus_kernel jsoncpp_lib)
  target_include_directories(animus_calls_media_probe PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${JSONCPP_INCLUDE_DIRS}
  )
  set_target_properties(animus_calls_media_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
  )
endif()

if(NOT ANIMUS_USE_SYSTEM_DROGON)
  # Whole-archive: a static archive linked into a shared library only pulls
  # objects referenced at .so link time, leaving partial-coverage undefined
  # symbols that executables (which get no lua54 via PRIVATE) cannot resolve.
  # Force every object in so the .so is self-contained.
  target_link_libraries(animus_kernel PRIVATE
    -Wl,--whole-archive lua54 -Wl,--no-whole-archive)
endif()

if(UNIX AND NOT APPLE)
  target_link_libraries(animus_kernel PRIVATE dl)
  find_package(CURL REQUIRED)
  find_package(OpenSSL REQUIRED)
  find_package(SQLite3 REQUIRED)
  target_link_libraries(animus_kernel PRIVATE CURL::libcurl SQLite::SQLite3 OpenSSL::Crypto OpenSSL::SSL sodium)
endif()

# Embedding support (optional)
if(ANIMUS_WITH_EMBEDDINGS AND ANIMUS_HAS_EMBEDDINGS)
  target_link_libraries(animus_kernel PRIVATE ${ANIMUS_EMBEDDING_LIBS})
  target_compile_definitions(animus_kernel PRIVATE ANIMUS_HAS_EMBEDDINGS=1)
  # ggml depends on zlib and pthreads
  find_package(ZLIB)
  if(ZLIB_FOUND)
    target_link_libraries(animus_kernel PRIVATE ZLIB::ZLIB)
  else()
    target_link_libraries(animus_kernel PRIVATE z)
  endif()
  find_package(Threads REQUIRED)
  target_link_libraries(animus_kernel PRIVATE Threads::Threads)
endif()

# PostgreSQL backend — always find headers/libs since PgDataStore.cpp is always compiled.
# The ANIMUS_WITH_POSTGRESQL define enables runtime PostgreSQL usage.
find_package(PostgreSQL REQUIRED)
target_include_directories(animus_kernel PRIVATE ${PostgreSQL_INCLUDE_DIRS})
target_link_libraries(animus_kernel PRIVATE ${PostgreSQL_LIBRARIES})
target_compile_definitions(animus_kernel PRIVATE ANIMUS_WITH_POSTGRESQL)

target_compile_features(animus_kernel PUBLIC cxx_std_20)

set_target_properties(animus_kernel PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist"
)

# ============================================================================
# Main Executable
# ============================================================================

add_executable(animusd
  src/main.cpp
)

target_link_libraries(animusd PRIVATE animus_kernel)

set_target_properties(animusd PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
  ENABLE_EXPORTS TRUE
)

target_link_options(animusd PRIVATE -rdynamic)

# ============================================================================
# Migration Tool (SQLite → PostgreSQL)
# ============================================================================

add_executable(animus-migrate
  src/migrate.cpp
  src/Migration.cpp
)

target_link_libraries(animus-migrate PRIVATE animus_kernel)

set_target_properties(animus-migrate PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
)

# ============================================================================
# Tests
# ============================================================================

if(ANIMUS_BUILD_TESTS)
    enable_testing()

    add_executable(animus_migration_tests
      tests/MigrationTests.cpp
      src/Migration.cpp
    )
    target_link_libraries(animus_migration_tests PRIVATE animus_kernel)
    target_include_directories(animus_migration_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_migration_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MigrationTests COMMAND animus_migration_tests)

    add_executable(animus_jobs_tests
      tests/JobsTests.cpp
    )
    target_link_libraries(animus_jobs_tests PRIVATE animus_kernel)
    set_target_properties(animus_jobs_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME JobsTests COMMAND animus_jobs_tests)

    add_executable(animus_message_queue_tests
      tests/MessageQueueTests.cpp
    )
    target_link_libraries(animus_message_queue_tests PRIVATE animus_kernel)
    set_target_properties(animus_message_queue_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MessageQueueTests COMMAND animus_message_queue_tests)

    add_executable(animus_module_loader_tests
      tests/ModuleLoaderTests.cpp
    )
    target_link_libraries(animus_module_loader_tests PRIVATE animus_kernel)
    target_include_directories(animus_module_loader_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_module_loader_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ModuleLoaderTests COMMAND animus_module_loader_tests)
    set_tests_properties(ModuleLoaderTests PROPERTIES
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    add_executable(animus_session_tests
      tests/SessionTests.cpp
    )
    target_link_libraries(animus_session_tests PRIVATE animus_kernel)
    set_target_properties(animus_session_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME SessionTests COMMAND animus_session_tests)

    add_executable(animus_admin_server_tests
      tests/AdminServerTests.cpp
    )
    target_link_libraries(animus_admin_server_tests PRIVATE animus_kernel)
    set_target_properties(animus_admin_server_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AdminServerTests COMMAND animus_admin_server_tests)

    add_executable(animus_admin_server_disabled_tests
      tests/AdminServerDisabledTests.cpp
    )
    target_link_libraries(animus_admin_server_disabled_tests PRIVATE animus_kernel)
    set_target_properties(animus_admin_server_disabled_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AdminServerDisabledTests COMMAND animus_admin_server_disabled_tests)

    add_executable(animus_agent_config_reload_tests
      tests/AgentConfigReloadTests.cpp
    )
    target_link_libraries(animus_agent_config_reload_tests PRIVATE animus_kernel)
    set_target_properties(animus_agent_config_reload_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AgentConfigReloadTests COMMAND animus_agent_config_reload_tests)

    add_executable(animus_llm_provider_tests
      tests/LLMProviderTests.cpp
    )
    target_link_libraries(animus_llm_provider_tests PRIVATE animus_kernel)
    set_target_properties(animus_llm_provider_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME LLMProviderTests COMMAND animus_llm_provider_tests)

    add_executable(animus_diary_tests
      tests/DiaryManagerTests.cpp
    )
    target_link_libraries(animus_diary_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_diary_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_diary_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME DiaryManagerTests COMMAND animus_diary_tests)

    add_executable(animus_scheduler_tests
      tests/SchedulerTests.cpp
    )
    target_link_libraries(animus_scheduler_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_scheduler_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_scheduler_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME SchedulerTests COMMAND animus_scheduler_tests)

    add_executable(animus_node_id_tests
      tests/NodeIdRangeTests.cpp
    )
    target_link_libraries(animus_node_id_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_node_id_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_node_id_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NodeIdRangeTests COMMAND animus_node_id_tests)

    add_executable(animus_pg_id_smoke
      tests/PgIdRangeSmoke.cpp
    )
    target_link_libraries(animus_pg_id_smoke PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_pg_id_smoke PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_pg_id_smoke PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME PgIdRangeSmoke COMMAND animus_pg_id_smoke)

    add_executable(animus_outbox_sync_tests
      tests/OutboxSyncTests.cpp
    )
    target_link_libraries(animus_outbox_sync_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_outbox_sync_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_outbox_sync_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME OutboxSyncTests COMMAND animus_outbox_sync_tests)

    add_executable(animus_peer_sync_tests
      tests/PeerSyncServiceTests.cpp
    )
    target_link_libraries(animus_peer_sync_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_peer_sync_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_peer_sync_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME PeerSyncServiceTests COMMAND animus_peer_sync_tests)

    add_executable(animus_pg_sync_smoke
      tests/PgSyncSmoke.cpp
    )
    target_link_libraries(animus_pg_sync_smoke PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_pg_sync_smoke PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_pg_sync_smoke PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME PgSyncSmoke COMMAND animus_pg_sync_smoke)

    add_executable(animus_consolidation_tests
      tests/ConsolidationTests.cpp
    )
    target_link_libraries(animus_consolidation_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_consolidation_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_consolidation_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ConsolidationTests COMMAND animus_consolidation_tests)

    add_executable(animus_tool_dispatch_tests
      tests/ToolDispatchTests.cpp
    )
    target_link_libraries(animus_tool_dispatch_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_tool_dispatch_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_tool_dispatch_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ToolDispatchTests COMMAND animus_tool_dispatch_tests)

    add_executable(animus_ontology_store_tests
      tests/OntologyStoreTests.cpp
    )
    target_link_libraries(animus_ontology_store_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_ontology_store_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_ontology_store_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME OntologyStoreTests COMMAND animus_ontology_store_tests)

    add_executable(animus_channel_context_store_tests
      tests/ChannelContextStoreTests.cpp
    )
    target_link_libraries(animus_channel_context_store_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_channel_context_store_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_channel_context_store_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ChannelContextStoreTests COMMAND animus_channel_context_store_tests)

    # Calls-lane dependency probe (ticket sketch #1): proves libdatachannel,
    # opus, and fvad resolve, link, and behave on every platform we build.
    if(ANIMUS_WITH_CALLS)
      add_executable(animus_call_deps_tests
        tests/CallDepsTests.cpp
      )
      target_link_libraries(animus_call_deps_tests PRIVATE datachannel opus fvad)
      set_target_properties(animus_call_deps_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME CallDepsTests COMMAND animus_call_deps_tests)

      add_executable(animus_signaling_client_tests
        tests/SignalingClientTests.cpp
        src/kernel/calls/SignalingClient.cpp
      )
      find_package(OpenSSL REQUIRED)
      target_link_libraries(animus_signaling_client_tests PRIVATE
        animus_kernel jsoncpp_lib OpenSSL::Crypto ${ANIMUS_DROGON_TARGET})
      target_include_directories(animus_signaling_client_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_signaling_client_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME SignalingClientTests COMMAND animus_signaling_client_tests)

      # #336: offline unit gates for the call adapter (policy + config
      # shape + verb error paths; live verbs ride the calls probe).
      add_executable(animus_call_adapter_tests
        tests/CallAdapterTests.cpp
      )
      target_link_libraries(animus_call_adapter_tests PRIVATE
        animus_kernel jsoncpp_lib)
      target_include_directories(animus_call_adapter_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_call_adapter_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME CallAdapterTests COMMAND animus_call_adapter_tests)

      # #360: the public-lane (hello-v2) call join against loopback fakes
      # — a tiny Talk OCS server and a hand-rolled signaling WebSocket.
      # The real HttpClient + SignalingClient run, so the wire is what is
      # asserted: request order, where the Cookie header is and is not,
      # flags, Basic auth, and the teardown after a refused call join.
      add_executable(animus_call_adapter_join_tests
        tests/CallAdapterJoinTests.cpp
      )
      find_package(OpenSSL REQUIRED)
      # #387: one scenario answers the seat's publisher offer with a peer
      # connection of its own, playing the media server.
      target_link_libraries(animus_call_adapter_join_tests PRIVATE
        animus_kernel jsoncpp_lib OpenSSL::Crypto datachannel)
      target_include_directories(animus_call_adapter_join_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_call_adapter_join_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME CallAdapterJoinTests COMMAND animus_call_adapter_join_tests)

      # 2026-12-04 email poll-fallback replay incident: adapter-level gates
      # through the REAL EmailAdapter and a REAL AgentConfigStore against a
      # loopback fake mail server (listing, single-message and inbox
      # endpoints, plus a scriptable websocket). A persisted cursor, advanced
      # and saved before every dispatch on both transports, is what keeps a
      # poll pass from dispatching anything already accounted: own sent mail
      # never, the inbox's existing mail never, nothing twice.
      add_executable(animus_email_poll_fallback_tests
        tests/EmailPollFallbackTests.cpp
      )
      find_package(OpenSSL REQUIRED)
      target_link_libraries(animus_email_poll_fallback_tests PRIVATE
        animus_kernel jsoncpp_lib OpenSSL::Crypto)
      target_include_directories(animus_email_poll_fallback_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_email_poll_fallback_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME EmailPollFallbackTests COMMAND animus_email_poll_fallback_tests)

      # #337: audio-in pipeline offline gates (pure helpers, segmentation
      # state machine, junk filters — deterministic VAD/STT stubs).
      add_executable(animus_audio_in_pipeline_tests
        tests/AudioInPipelineTests.cpp
        src/kernel/calls/AudioInPipeline.cpp
      )
      target_link_libraries(animus_audio_in_pipeline_tests PRIVATE
        animus_kernel jsoncpp_lib)
      target_include_directories(animus_audio_in_pipeline_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_audio_in_pipeline_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME AudioInPipelineTests COMMAND animus_audio_in_pipeline_tests)

      # #338: audio-out pipeline offline gates — WAV chunk walk and its
      # named rejections, the polyphase resampler, the Opus frame contract
      # through a real decode roundtrip, the pacer on a fake clock.
      add_executable(animus_audio_out_pipeline_tests
        tests/AudioOutPipelineTests.cpp
        src/kernel/calls/AudioOutPipeline.cpp
      )
      # The kernel links opus PRIVATE and this suite decodes every packet
      # it produces, so the codec is linked here as well.
      target_link_libraries(animus_audio_out_pipeline_tests PRIVATE
        animus_kernel jsoncpp_lib opus)
      target_include_directories(animus_audio_out_pipeline_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_audio_out_pipeline_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
      add_test(NAME AudioOutPipelineTests COMMAND animus_audio_out_pipeline_tests)

      # #337 leg-3 replay gate: real fvad over the Phase-0 capture vs the
      # Python reference manifest (operational tool — audio is
      # workspace-internal, never in the repo).
      add_executable(animus_audio_in_replay
        tools/audio_in_replay.cpp
        src/kernel/calls/AudioInPipeline.cpp
      )
      target_link_libraries(animus_audio_in_replay PRIVATE
        jsoncpp_lib fvad)
      target_include_directories(animus_audio_in_replay PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_audio_in_replay PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )

      # #336 live acceptance gate: drives the real CallAdapter through
      # join -> status -> leave against production (secrets via --config
      # file, never argv). Operational tool, not a ctest (needs a live
      # signaling server + seat credentials).
      add_executable(animus_call_adapter_probe
        tools/call_adapter_probe.cpp
        src/kernel/channel/CallAdapter.cpp
        src/kernel/calls/SignalingClient.cpp
      )
      # This target compiles CallAdapter.cpp itself, so it needs the
      # calls-lane libs the kernel links PRIVATE — the media wiring gave
      # CallAdapter.cpp its rtc/ includes, and only the datachannel target
      # carries that include dir.
      target_link_libraries(animus_call_adapter_probe PRIVATE
        animus_kernel jsoncpp_lib OpenSSL::Crypto ${ANIMUS_DROGON_TARGET}
        datachannel opus fvad)
      target_include_directories(animus_call_adapter_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${JSONCPP_INCLUDE_DIRS}
      )
      set_target_properties(animus_call_adapter_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
      )
    endif()

    add_executable(animus_media_vault_tests
      tests/MediaVaultTests.cpp
    )
    target_link_libraries(animus_media_vault_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_media_vault_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_media_vault_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MediaVaultTests COMMAND animus_media_vault_tests)

    add_executable(animus_describe_tests
      tests/DescribeServiceTests.cpp
    )
    target_link_libraries(animus_describe_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_describe_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_describe_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME DescribeServiceTests COMMAND animus_describe_tests)

    add_executable(animus_describe_tool_tests
      tests/DescribeToolTests.cpp
    )
    target_link_libraries(animus_describe_tool_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_describe_tool_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_describe_tool_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME DescribeToolTests COMMAND animus_describe_tool_tests)

    add_executable(animus_local_vlm_tests
      tests/LocalVlmEngineTests.cpp
    )
    target_link_libraries(animus_local_vlm_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_local_vlm_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_local_vlm_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME LocalVlmEngineTests COMMAND animus_local_vlm_tests)

    add_executable(animus_cloud_vlm_tests
      tests/CloudVlmEngineTests.cpp
    )
    target_link_libraries(animus_cloud_vlm_tests PRIVATE animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_cloud_vlm_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_cloud_vlm_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME CloudVlmEngineTests COMMAND animus_cloud_vlm_tests)

    add_executable(animus_auth_manager_tests
      tests/AuthManagerTests.cpp
    )
    target_link_libraries(animus_auth_manager_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_auth_manager_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_auth_manager_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AuthManagerTests COMMAND animus_auth_manager_tests)

    add_executable(animus_node_manager_binding_tests
      tests/NodeManagerBindingTests.cpp
    )
    target_link_libraries(animus_node_manager_binding_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_node_manager_binding_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_node_manager_binding_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NodeManagerBindingTests COMMAND animus_node_manager_binding_tests)

    add_executable(animus_cortex_tests
      tests/CortexTests.cpp
    )
    target_link_libraries(animus_cortex_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_cortex_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_cortex_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME CortexTests COMMAND animus_cortex_tests)

    add_executable(animus_datastore_concurrency_tests
      tests/DataStoreConcurrencyTests.cpp
    )
    target_link_libraries(animus_datastore_concurrency_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_datastore_concurrency_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_datastore_concurrency_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME DataStoreConcurrencyTests COMMAND animus_datastore_concurrency_tests)

    add_executable(animus_reply_resolution_tests
      tests/ReplyResolutionTests.cpp
    )
    target_link_libraries(animus_reply_resolution_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_reply_resolution_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_reply_resolution_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ReplyResolutionTests COMMAND animus_reply_resolution_tests)

    add_executable(animus_connection_supervisor_tests
      tests/ConnectionSupervisorTests.cpp
      src/kernel/channel/ConnectionSupervisor.cpp
    )
    find_package(OpenSSL REQUIRED)
    target_link_libraries(animus_connection_supervisor_tests PRIVATE
      animus_kernel jsoncpp_lib OpenSSL::Crypto ${ANIMUS_DROGON_TARGET})
    target_include_directories(animus_connection_supervisor_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_connection_supervisor_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ConnectionSupervisorTests COMMAND animus_connection_supervisor_tests)

    add_executable(animus_api_package_store_tests
      tests/ApiPackageStoreTests.cpp
    )
    target_link_libraries(animus_api_package_store_tests PRIVATE animus_kernel)
    target_include_directories(animus_api_package_store_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    target_compile_definitions(animus_api_package_store_tests PRIVATE
      ANIMUS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    set_target_properties(animus_api_package_store_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ApiPackageStoreTests COMMAND animus_api_package_store_tests)

    add_executable(animus_database_config_tests
      tests/DatabaseConfigTests.cpp
    )
    target_link_libraries(animus_database_config_tests PRIVATE animus_kernel)
    set_target_properties(animus_database_config_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME DatabaseConfigTests COMMAND animus_database_config_tests)

    add_executable(animus_registry_client_tests
      tests/RegistryClientTests.cpp
    )
    target_link_libraries(animus_registry_client_tests PRIVATE animus_kernel)
    set_target_properties(animus_registry_client_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME RegistryClientTests COMMAND animus_registry_client_tests)

    add_executable(animus_secrets_vault_tests
      tests/SecretsVaultTests.cpp
    )
    target_link_libraries(animus_secrets_vault_tests PRIVATE animus_kernel)
    set_target_properties(animus_secrets_vault_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME SecretsVaultTests COMMAND animus_secrets_vault_tests)

    add_executable(animus_provider_store_tests
      tests/ProviderStoreTests.cpp
    )
    target_link_libraries(animus_provider_store_tests PRIVATE animus_kernel)
    set_target_properties(animus_provider_store_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ProviderStoreTests COMMAND animus_provider_store_tests)

    add_executable(animus_manifest_v1_tests
      tests/ManifestV1Tests.cpp
    )
    target_link_libraries(animus_manifest_v1_tests PRIVATE
      animus_kernel jsoncpp_lib OpenSSL::Crypto)
    target_include_directories(animus_manifest_v1_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    target_compile_definitions(animus_manifest_v1_tests PRIVATE
      ANIMUS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    set_target_properties(animus_manifest_v1_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ManifestV1Tests COMMAND animus_manifest_v1_tests)

    add_executable(animus_api_runtime_tests
      tests/ApiRuntimeTests.cpp
    )
    target_link_libraries(animus_api_runtime_tests PRIVATE
      animus_kernel jsoncpp_lib ${ANIMUS_DROGON_TARGET})
    target_include_directories(animus_api_runtime_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_api_runtime_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ApiRuntimeTests COMMAND animus_api_runtime_tests)

    add_executable(animus_memory_file_store_tests
      tests/MemoryFileStoreTests.cpp
    )
    target_link_libraries(animus_memory_file_store_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_memory_file_store_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_memory_file_store_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MemoryFileStoreTests COMMAND animus_memory_file_store_tests)

    add_executable(animus_active_memory_tests
      tests/ActiveMemoryProviderTests.cpp
    )
    target_link_libraries(animus_active_memory_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_active_memory_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_active_memory_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ActiveMemoryProviderTests COMMAND animus_active_memory_tests)

    add_executable(animus_temporal_context_tests
      tests/TemporalContextProviderTests.cpp
    )
    target_link_libraries(animus_temporal_context_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_temporal_context_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_temporal_context_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME TemporalContextProviderTests COMMAND animus_temporal_context_tests)

    add_executable(animus_utf8_text_tests
      tests/Utf8TextTests.cpp
    )
    target_link_libraries(animus_utf8_text_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_utf8_text_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_utf8_text_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME Utf8TextTests COMMAND animus_utf8_text_tests)

    add_executable(animus_memory_search_tests
      tests/MemorySearchTests.cpp
    )
    target_link_libraries(animus_memory_search_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_memory_search_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_memory_search_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MemorySearchTests COMMAND animus_memory_search_tests)

    add_executable(animus_memory_store_layer_seeding_tests
      tests/MemoryStoreLayerSeedingTests.cpp
    )
    target_link_libraries(animus_memory_store_layer_seeding_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_memory_store_layer_seeding_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_memory_store_layer_seeding_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MemoryStoreLayerSeedingTests COMMAND animus_memory_store_layer_seeding_tests)
    add_executable(animus_agent_deletion_cleanup_tests
      tests/AgentManagerDeletionCleanupTests.cpp
    )
    target_link_libraries(animus_agent_deletion_cleanup_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_agent_deletion_cleanup_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_agent_deletion_cleanup_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AgentManagerDeletionCleanupTests COMMAND animus_agent_deletion_cleanup_tests)

    add_executable(animus_lua_tests
      tests/LuaTests.cpp
    )
    target_link_libraries(animus_lua_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_lua_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_lua_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME LuaTests COMMAND animus_lua_tests)

    add_executable(animus_irc_interface_tests
      tests/IrcInterfaceTests.cpp
    )
    target_link_libraries(animus_irc_interface_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_irc_interface_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_irc_interface_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME IrcInterfaceTests COMMAND animus_irc_interface_tests)

    add_executable(animus_healer_tests
      tests/SharedScriptHealerTests.cpp
    )
    target_link_libraries(animus_healer_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_healer_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_healer_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME SharedScriptHealerTests COMMAND animus_healer_tests)

    add_executable(animus_social_tool_tests
      tests/ChannelsToolTests.cpp
    )
    target_link_libraries(animus_social_tool_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_social_tool_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_social_tool_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ChannelsToolTests COMMAND animus_social_tool_tests)

    add_executable(animus_file_tool_tests
      tests/FileToolTests.cpp
    )
    target_link_libraries(animus_file_tool_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_file_tool_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_file_tool_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME FileToolTests COMMAND animus_file_tool_tests)

    add_executable(animus_media_outdir_tests
      tests/MediaOutputDirTests.cpp
    )
    target_link_libraries(animus_media_outdir_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_media_outdir_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_media_outdir_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME MediaOutputDirTests COMMAND animus_media_outdir_tests)

    add_executable(animus_admin_observation_tests
      tests/AdminObservationTests.cpp
    )
    target_link_libraries(animus_admin_observation_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_admin_observation_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_admin_observation_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME AdminObservationTests COMMAND animus_admin_observation_tests)

    add_executable(animus_embedding_sweep_tests
      tests/EmbeddingSweepTests.cpp
    )
    target_link_libraries(animus_embedding_sweep_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_embedding_sweep_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_embedding_sweep_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME EmbeddingSweepTests COMMAND animus_embedding_sweep_tests)

    add_executable(animus_channel_helpers_tests
      tests/ChannelHelpersTests.cpp
    )
    target_link_libraries(animus_channel_helpers_tests PRIVATE jsoncpp_lib)
    target_include_directories(animus_channel_helpers_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/include
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_channel_helpers_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ChannelHelpersTests COMMAND animus_channel_helpers_tests)

    add_executable(animus_channel_manager_tests
      tests/ChannelManagerTests.cpp
    )
    target_link_libraries(animus_channel_manager_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_channel_manager_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_channel_manager_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ChannelManagerTests COMMAND animus_channel_manager_tests)

    # #337-notify: offline unit gates for Talk call lifecycle notices —
    # the pure decision seam (identifier + room token + config ->
    # notice-or-drop) plus the config allowlist acceptance.
    add_executable(animus_nextcloud_call_notice_tests
      tests/NextcloudCallNoticeTests.cpp
    )
    target_link_libraries(animus_nextcloud_call_notice_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_nextcloud_call_notice_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_nextcloud_call_notice_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NextcloudCallNoticeTests COMMAND animus_nextcloud_call_notice_tests)

    # #370: offline unit gates for the Talk room watch list — the two
    # stored shapes of `watch_tokens` (an array, or that array encoded as
    # a string) read the same, and a value that cannot be read is reported.
    add_executable(animus_nextcloud_watch_list_tests
      tests/NextcloudWatchListTests.cpp
    )
    target_link_libraries(animus_nextcloud_watch_list_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_nextcloud_watch_list_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_nextcloud_watch_list_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NextcloudWatchListTests COMMAND animus_nextcloud_watch_list_tests)

    # #337 follow-up, own-message skip by user id: offline unit gates for the
    # account-identity seam — the /cloud/user payload -> user id parse, and
    # the login-name-or-user-id self test the Talk poll loop applies to own
    # messages and own mentions.
    add_executable(animus_nextcloud_own_message_tests
      tests/NextcloudOwnMessageTests.cpp
    )
    target_link_libraries(animus_nextcloud_own_message_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_nextcloud_own_message_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_nextcloud_own_message_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NextcloudOwnMessageTests COMMAND animus_nextcloud_own_message_tests)

    # #360: BuildCookieHeader — the pure cookie-jar builder the calls
    # adapter uses on the public lane (Talk sets several cookies on a
    # room join; the call join needs them all, without attributes).
    add_executable(animus_cookie_header_tests
      tests/CookieHeaderTests.cpp
    )
    target_link_libraries(animus_cookie_header_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_cookie_header_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_cookie_header_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME CookieHeaderTests COMMAND animus_cookie_header_tests)

    add_executable(animus_crypto_utils_tests
      tests/CryptoUtilsTests.cpp
    )
    target_link_libraries(animus_crypto_utils_tests PRIVATE animus_kernel OpenSSL::Crypto)
    target_include_directories(animus_crypto_utils_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_crypto_utils_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME CryptoUtilsTests COMMAND animus_crypto_utils_tests)

    add_executable(animus_node_identity_tests
      tests/NodeIdentityTests.cpp
    )
    target_link_libraries(animus_node_identity_tests PRIVATE animus_kernel OpenSSL::Crypto)
    target_include_directories(animus_node_identity_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_node_identity_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME NodeIdentityTests COMMAND animus_node_identity_tests)

    add_executable(animus_federation_keys_tests
      tests/FederationKeysTests.cpp
    )
    target_link_libraries(animus_federation_keys_tests PRIVATE animus_kernel OpenSSL::Crypto)
    target_include_directories(animus_federation_keys_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_federation_keys_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME FederationKeysTests COMMAND animus_federation_keys_tests)

    add_executable(animus_email_tool_reply_tests
      tests/EmailToolReplyTests.cpp
    )
    target_link_libraries(animus_email_tool_reply_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_email_tool_reply_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_email_tool_reply_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME EmailToolReplyTests COMMAND animus_email_tool_reply_tests)

    add_executable(animus_tool_call_sanitizer_tests
      tests/ToolCallSanitizerTests.cpp
    )
    target_link_libraries(animus_tool_call_sanitizer_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_tool_call_sanitizer_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_tool_call_sanitizer_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ToolCallSanitizerTests COMMAND animus_tool_call_sanitizer_tests)

    add_executable(animus_active_mode_tests
      tests/ActiveModeTests.cpp
    )
    target_link_libraries(animus_active_mode_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_active_mode_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_active_mode_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ActiveModeTests COMMAND animus_active_mode_tests)

    add_executable(animus_active_loop_tests
      tests/ActiveLoopTests.cpp
    )
    target_link_libraries(animus_active_loop_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_active_loop_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_active_loop_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ActiveLoopTests COMMAND animus_active_loop_tests)

    add_executable(animus_active_runtime_tests
      tests/ActiveRuntimeTests.cpp
    )
    target_link_libraries(animus_active_runtime_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_active_runtime_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    # One test compares the kernel's default mission with the design doc.
    target_compile_definitions(animus_active_runtime_tests PRIVATE
      ANIMUS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    set_target_properties(animus_active_runtime_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME ActiveRuntimeTests COMMAND animus_active_runtime_tests)

    add_executable(animus_email_attachment_tests
      tests/EmailToolAttachmentTests.cpp
    )
    target_link_libraries(animus_email_attachment_tests PRIVATE animus_kernel jsoncpp_lib)
    target_include_directories(animus_email_attachment_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${JSONCPP_INCLUDE_DIRS}
    )
    set_target_properties(animus_email_attachment_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME EmailToolAttachmentTests COMMAND animus_email_attachment_tests)

    add_executable(animus_signal_protocol_tests
      tests/SignalProtocolTests.cpp
    )
    target_link_libraries(animus_signal_protocol_tests PRIVATE animus_kernel)
    target_include_directories(animus_signal_protocol_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    set_target_properties(animus_signal_protocol_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/bin"
    )
    add_test(NAME SignalProtocolTests COMMAND animus_signal_protocol_tests)

    # #265: fail if scripts/*.lua drifts from state/lua/_shared/*.lua —
    # the runtime ships _shared/, feature work lands in scripts/; the two
    # trees diverged silently three times before this guard.
    add_test(NAME LuaAdapterSyncGuard
      COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/lua_adapter_sync_guard.cmake")
endif()

# ============================================================================
# Markdown renderer tests (#156) — golden/degrade/hostile, plain lua.
# Needs the lua interpreter; hosts without it skip the suite (the golden
# files and corpus are committed, so any lua-equipped host runs it).
# ============================================================================

find_program(LUA_EXECUTABLE lua)
if(LUA_EXECUTABLE)
    add_test(NAME MarkdownRendererTests
      COMMAND ${LUA_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/markdown-renderer-test.lua")
    set_tests_properties(MarkdownRendererTests PROPERTIES
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME LinkCardTests
      COMMAND ${LUA_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/link-card-test.lua")
    set_tests_properties(LinkCardTests PROPERTIES
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
else()
    message(STATUS "lua not found — MarkdownRendererTests skipped")
endif()

# ============================================================================
# Example module (smoke test for the module loader)
# ============================================================================

add_library(animus_module_example_hello SHARED
  modules/example/hello/hello_module.cpp
)

target_link_libraries(animus_module_example_hello PRIVATE animus_sdk)
target_compile_definitions(animus_module_example_hello PRIVATE ANIMUS_SDK_BUILDING_DLL)

set_target_properties(animus_module_example_hello PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/modules"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dist/modules"
)
