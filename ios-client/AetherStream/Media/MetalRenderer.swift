import CoreVideo
import Foundation
import Metal
import MetalKit
import SwiftUI

private struct FrameUniforms {
    var scale: SIMD2<Float>
    var isFullRange: Int32
    var padding: Int32 = 0
}

final class MetalVideoRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let commandQueue: MTLCommandQueue
    private let pipelineState: MTLRenderPipelineState
    private var textureCache: CVMetalTextureCache?

    private let bufferLock = NSLock()
    private var latestPixelBuffer: CVPixelBuffer?
    private var hasNewFrame = false
    private var framesPresented = 0
    private weak var targetView: MTKView?

    private(set) var lastVideoRect: CGRect = .zero

    override init() {
        guard let dev = MTLCreateSystemDefaultDevice(),
              let queue = dev.makeCommandQueue(),
              let lib = dev.makeDefaultLibrary(),
              let vfn = lib.makeFunction(name: "aetherVertex"),
              let ffn = lib.makeFunction(name: "aetherFragmentNV12") else {
            fatalError("Metal device or default shaders unavailable")
        }
        self.device = dev
        self.commandQueue = queue

        let desc = MTLRenderPipelineDescriptor()
        desc.vertexFunction = vfn
        desc.fragmentFunction = ffn
        desc.colorAttachments[0].pixelFormat = .bgra8Unorm
        do {
            self.pipelineState = try dev.makeRenderPipelineState(descriptor: desc)
        } catch {
            fatalError("Failed to compile Metal render pipeline: \(error)")
        }

        super.init()
        CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, dev, nil, &textureCache)
    }

    func attach(to mtkView: MTKView) {
        mtkView.device = device
        mtkView.colorPixelFormat = .bgra8Unorm
        mtkView.framebufferOnly = true
        mtkView.enableSetNeedsDisplay = false
        mtkView.isPaused = false
        // Match display max refresh rate (60Hz or 120Hz ProMotion)
        mtkView.preferredFramesPerSecond = max(60, UIScreen.main.maximumFramesPerSecond)
        // Double-buffering eliminates 1 full frame of triple-buffer presentation latency!
        if let metalLayer = mtkView.layer as? CAMetalLayer {
            metalLayer.maximumDrawableCount = 2
        }
        mtkView.clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
        mtkView.delegate = self
        self.targetView = mtkView
    }

    func enqueue(pixelBuffer: CVPixelBuffer) {
        bufferLock.lock()
        latestPixelBuffer = pixelBuffer
        hasNewFrame = true
        bufferLock.unlock()
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {
        bufferLock.lock()
        if latestPixelBuffer != nil { hasNewFrame = true }
        bufferLock.unlock()
    }

    func draw(in view: MTKView) {
        bufferLock.lock()
        let isNew = hasNewFrame
        let pb = isNew ? latestPixelBuffer : nil
        hasNewFrame = false
        bufferLock.unlock()

        // Skip redundant draws when no fresh decoded frame arrived so drawables remain free
        guard let pixelBuffer = pb,
              let cache = textureCache,
              let drawable = view.currentDrawable,
              let passDesc = view.currentRenderPassDescriptor,
              let cmdBuf = commandQueue.makeCommandBuffer(),
              let encoder = cmdBuf.makeRenderCommandEncoder(descriptor: passDesc) else {
            return
        }

        let w = CVPixelBufferGetWidthOfPlane(pixelBuffer, 0)
        let h = CVPixelBufferGetHeightOfPlane(pixelBuffer, 0)
        let cw = CVPixelBufferGetWidthOfPlane(pixelBuffer, 1)
        let ch = CVPixelBufferGetHeightOfPlane(pixelBuffer, 1)

        var yCvTex: CVMetalTexture?
        var uvCvTex: CVMetalTexture?
        guard CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, cache, pixelBuffer, nil, .r8Unorm, w, h, 0, &yCvTex
        ) == kCVReturnSuccess,
              CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pixelBuffer, nil, .rg8Unorm, cw, ch, 1, &uvCvTex
              ) == kCVReturnSuccess,
              let yTex = yCvTex.flatMap({ CVMetalTextureGetTexture($0) }),
              let uvTex = uvCvTex.flatMap({ CVMetalTextureGetTexture($0) }) else {
            encoder.endEncoding()
            return
        }

        // Aspect-fit scaling
        let viewW = max(1.0, Double(view.drawableSize.width))
        let viewH = max(1.0, Double(view.drawableSize.height))
        let videoAspect = Double(w) / Double(max(1, h))
        let viewAspect = viewW / viewH
        var scaleX: Float = 1.0
        var scaleY: Float = 1.0
        if videoAspect > viewAspect {
            scaleY = Float(viewAspect / videoAspect)
        } else {
            scaleX = Float(videoAspect / viewAspect)
        }

        let bounds = view.bounds
        let rectW = bounds.width * CGFloat(scaleX)
        let rectH = bounds.height * CGFloat(scaleY)
        lastVideoRect = CGRect(
            x: (bounds.width - rectW) * 0.5,
            y: (bounds.height - rectH) * 0.5,
            width: rectW,
            height: rectH
        )

        let pf = CVPixelBufferGetPixelFormatType(pixelBuffer)
        let isFullRange: Int32 = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ? 1 : 0
        var uniforms = FrameUniforms(scale: SIMD2<Float>(scaleX, scaleY), isFullRange: isFullRange)

        encoder.setRenderPipelineState(pipelineState)
        encoder.setVertexBytes(&uniforms, length: MemoryLayout<FrameUniforms>.stride, index: 0)
        encoder.setFragmentBytes(&uniforms, length: MemoryLayout<FrameUniforms>.stride, index: 0)
        encoder.setFragmentTexture(yTex, index: 0)
        encoder.setFragmentTexture(uvTex, index: 1)
        encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        encoder.endEncoding()

        cmdBuf.present(drawable)
        cmdBuf.commit() // Asynchronous GPU commit — never blocks main thread with waitUntilCompleted()

        framesPresented += 1
        if framesPresented & 63 == 0 {
            CVMetalTextureCacheFlush(cache, 0)
        }
    }
}

struct MetalVideoView: UIViewRepresentable {
    let renderer: MetalVideoRenderer

    func makeUIView(context: Context) -> MTKView {
        let view = MTKView()
        view.backgroundColor = .black
        renderer.attach(to: view)
        return view
    }

    func updateUIView(_ uiView: MTKView, context: Context) {}
}
