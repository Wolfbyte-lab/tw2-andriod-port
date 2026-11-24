// Focused graph algorithm regression. Uses SDK headers and exact source methods
// extracted by run_registration_test.py, not the complete codegen executable.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdint>
// GCC11 host-test shim only: SDK uses C++23 byteswap; graph test never calls it.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 12
namespace std { template<class T> constexpr T byteswap(T x) {
    if constexpr (sizeof(T)==8) return __builtin_bswap64(x);
    else if constexpr (sizeof(T)==4) return __builtin_bswap32(x);
    else if constexpr (sizeof(T)==2) return __builtin_bswap16(x);
    else return x;
} }
#endif
#include <rex/codegen/function_graph.h>
#define REXCODEGEN_TRACE(...) ((void)0)
#define REXCODEGEN_DEBUG(...) ((void)0)
namespace rex::codegen {
#include "registration_methods.inc"
}
using namespace rex::codegen;
int main() {
    FunctionGraph graph;
    assert(graph.beginInitialRegistration());
    assert(!graph.beginInitialRegistration());
    auto start = std::chrono::steady_clock::now();
    for (uint32_t i=0; i<77295; ++i)
        graph.addFunction(0x82000000+i*4,4,FunctionAuthority::PDATA,true);
    graph.endInitialRegistration();
    assert(graph.functionCount()==77295);
    assert(!graph.beginInitialRegistration());
    auto elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    // Reactive behavior after initial phase must be retained.
    auto* caller=graph.addFunction(0x90000000,4,FunctionAuthority::DISCOVERED,true);
    graph.addUnresolvedJumpToFunction(0x90000000,0x90000000,0x90000100,false,false);
    graph.addFunction(0x90000100,4,FunctionAuthority::DISCOVERED,true);
    assert(caller->unresolvedJumps().empty());
    assert(caller->tailCalls().size()==1);
    // Removed and replaced owners cannot leave stale pointers in notifications.
    graph.addUnresolvedJumpToFunction(0x90000000,0x90000004,0x90000200,false,false);
    assert(graph.removeFunction(0x90000000));
    graph.addFunction(0x90000200,4,FunctionAuthority::DISCOVERED,true);
    auto* replaced=graph.addFunction(0x91000000,4,FunctionAuthority::DISCOVERED,true);
    graph.addUnresolvedJumpToFunction(0x91000000,0x91000000,0x91000100,false,false);
    replaced=graph.addFunction(0x91000000,4,FunctionAuthority::CONFIG,true);
    graph.addFunction(0x91000100,4,FunctionAuthority::DISCOVERED,true);
    assert(replaced->tailCalls().empty());
    // A wrong target must leave the unresolved edge untouched.
    graph.addUnresolvedJumpToFunction(0x91000000,0x91000004,0x92000100,false,false);
    graph.addFunction(0x92000200,4,FunctionAuthority::DISCOVERED,true);
    assert(replaced->unresolvedJumps().size()==1);
    graph.addFunction(0x92000100,4,FunctionAuthority::DISCOVERED,true);
    assert(replaced->unresolvedJumps().empty());
    printf("PASS: 77295 registrations in %.3fs; normal reactive resolution preserved\n",elapsed);
}
