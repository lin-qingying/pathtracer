// M1 AS spike: build 2 bottom-level acceleration structures (triangles)
// and assemble them into a top-level AS. Verifies rt_core end-to-end.
#include "mcptracer/rt_core.h"

#include <cstdio>

int main() {
    using namespace mcptracer::rt;
    Context ctx;
    if (!ctx.init("mcptracer-as-spike")) {
        std::printf("[as-spike] FAIL: no RT device\n");
        return 1;
    }

    // Triangle 1: flat quad in XZ plane (2 triangles = 6 vertices), at y=0.
    std::vector<float> quad1 = {
        -1.0f, 0.0f, -1.0f,
         1.0f, 0.0f, -1.0f,
         1.0f, 0.0f,  1.0f,
        -1.0f, 0.0f, -1.0f,
         1.0f, 0.0f,  1.0f,
        -1.0f, 0.0f,  1.0f,
    };
    // Quad 2: translated +3 in X.
    std::vector<float> quad2 = quad1;
    for (size_t i = 0; i < quad2.size(); i += 3) quad2[i] += 3.0f;

    Blas a, b;
    if (!a.build(ctx, quad1, 12, 2)) {
        std::printf("[as-spike] FAIL: BLAS A build\n");
        return 2;
    }
    std::printf("[as-spike] BLAS A built, address=0x%llx\n", (unsigned long long)a.address);
    if (!b.build(ctx, quad2, 12, 2)) {
        std::printf("[as-spike] FAIL: BLAS B build\n");
        return 3;
    }
    std::printf("[as-spike] BLAS B built, address=0x%llx\n", (unsigned long long)b.address);

    Tlas tlas;
    if (!tlas.build(ctx, {a.address, b.address})) {
        std::printf("[as-spike] FAIL: TLAS build\n");
        return 4;
    }
    std::printf("[as-spike] TLAS built with 2 instances, address=0x%llx\n",
                (unsigned long long)tlas.address);
    std::printf("[as-spike] RESULT: PASS - BLAS x2 + TLAS built\n");
    return 0;
}
