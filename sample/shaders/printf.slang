// The shader for printf.c. Nothing here knows about shader_printf: it is plain printf.
struct PushConstants {
    float scale;
};
[[vk::push_constant]] ConstantBuffer<PushConstants> pc;

[shader("compute")]
[numthreads(4, 1, 1)]
void main(uint3 thread : SV_DispatchThreadID) {
    uint id = thread.x;
    float value = float(id) * pc.scale;
    printf("invocation %u: value = %.2f", id, value);
    if (id == 0) {
        printf("vector %v3f, hex 0x%08x, signed %d", float3(1.0, 2.5, -3.0), 0xCAFEu, -42);
    }
}
