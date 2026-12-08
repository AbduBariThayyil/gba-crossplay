import SwiftUI
import MetalKit

struct MetalView: UIViewRepresentable {
    func makeCoordinator() -> Coordinator {
        Coordinator()
    }

    func makeUIView(context: Context) -> MTKView {
        let mtkView = MTKView()
        mtkView.delegate = context.coordinator
        mtkView.device = MTLCreateSystemDefaultDevice()
        mtkView.framebufferOnly = true
        mtkView.colorPixelFormat = .bgra8Unorm
        mtkView.clearColor = MTLClearColor(red: 0.04, green: 0.04, blue: 0.06, alpha: 1.0)
        mtkView.preferredFramesPerSecond = 60
        mtkView.presentsWithTransaction = false
        return mtkView
    }

    func updateUIView(_ uiView: MTKView, context: Context) {}

    class Coordinator: NSObject, MTKViewDelegate {
        var commandQueue: MTLCommandQueue?
        var pipelineState: MTLRenderPipelineState?
        var samplerState: MTLSamplerState?
        var texture: MTLTexture?

        override init() {
            super.init()
            guard let device = MTLCreateSystemDefaultDevice() else { return }
            self.commandQueue = device.makeCommandQueue()

            let shaderSource = """
            #include <metal_stdlib>
            using namespace metal;
            struct VertexOut {
                float4 position [[position]];
                float2 texCoord;
            };
            vertex VertexOut vertex_main(uint vid [[vertex_id]]) {
                const float2 pos[4] = { {-1.0, -1.0}, {1.0, -1.0}, {-1.0, 1.0}, {1.0, 1.0} };
                const float2 uv[4]  = { {0.0, 1.0}, {1.0, 1.0}, {0.0, 0.0}, {1.0, 0.0} };
                VertexOut out;
                out.position = float4(pos[vid], 0.0, 1.0);
                out.texCoord = uv[vid];
                return out;
            }
            fragment float4 fragment_main(VertexOut in [[stage_in]],
                                          texture2d<float> tex [[texture(0)]],
                                          sampler samp [[sampler(0)]]) {
                return tex.sample(samp, in.texCoord);
            }
            """

            if let library = try? device.makeLibrary(source: shaderSource, options: nil) {
                let pipeDesc = MTLRenderPipelineDescriptor()
                pipeDesc.vertexFunction = library.makeFunction(name: "vertex_main")
                pipeDesc.fragmentFunction = library.makeFunction(name: "fragment_main")
                pipeDesc.colorAttachments[0].pixelFormat = .bgra8Unorm
                self.pipelineState = try? device.makeRenderPipelineState(descriptor: pipeDesc)
            }

            let sampDesc = MTLSamplerDescriptor()
            sampDesc.minFilter = .nearest
            sampDesc.magFilter = .nearest
            self.samplerState = device.makeSamplerState(descriptor: sampDesc)

            let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm,
                                                                 width: 240,
                                                                 height: 160,
                                                                 mipmapped: false)
            desc.usage = [.shaderRead]
            self.texture = device.makeTexture(descriptor: desc)
        }

        func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

        func draw(in view: MTKView) {
            guard let drawable = view.currentDrawable,
                  let passDesc = view.currentRenderPassDescriptor,
                  let cmdBuf = commandQueue?.makeCommandBuffer(),
                  let encoder = cmdBuf.makeRenderCommandEncoder(descriptor: passDesc) else {
                return
            }

            if let texture = self.texture,
               let pipeline = self.pipelineState,
               let sampler = self.samplerState {
                let pixels = EmulatorBridge.shared.getVideoBuffer()
                let region = MTLRegionMake2D(0, 0, 240, 160)
                texture.replace(region: region, mipmapLevel: 0, withBytes: pixels, bytesPerRow: 240 * 4)

                encoder.setRenderPipelineState(pipeline)
                encoder.setFragmentTexture(texture, index: 0)
                encoder.setFragmentSamplerState(sampler, index: 0)
                encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
            }

            encoder.endEncoding()
            cmdBuf.present(drawable)
            cmdBuf.commit()
        }
    }
}
