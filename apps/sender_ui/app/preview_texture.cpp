#include "app/preview_texture.hpp"

#include <cstring>

#if defined(_WIN32)
#include <d3d11.h>
#endif

namespace lvs::ui {

bool PreviewTexture::update_sdl(SDL_Renderer* renderer, lvs::SenderEngine& engine, int slot_index) {
    if (!renderer) return false;
    auto fg = engine.acquire_slot_preview(slot_index, last_seq_);
    if (!fg) return false;
    const auto& v = fg.view();
    if (!v.data || v.width <= 0 || v.height <= 0) return false;

    if (!tex_ || width_ != v.width || height_ != v.height) {
        if (tex_) {
            SDL_DestroyTexture(tex_);
            tex_ = nullptr;
        }
        tex_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_BGRA32, SDL_TEXTUREACCESS_STREAMING, v.width, v.height);
        if (!tex_) return false;
        SDL_SetTextureScaleMode(tex_, SDL_SCALEMODE_LINEAR);
        width_  = v.width;
        height_ = v.height;
    }
    if (!SDL_UpdateTexture(tex_, nullptr, v.data, v.stride)) return false;
    last_seq_  = v.frame_seq;
    has_frame_ = true;
    return true;
}

#if defined(_WIN32)
bool PreviewTexture::update_d3d11(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                  lvs::SenderEngine& engine, int slot_index) {
    if (!dev || !ctx) return false;
    auto fg = engine.acquire_slot_preview(slot_index, last_seq_);
    if (!fg) return false;
    const auto& v = fg.view();
    if (!v.data || v.width <= 0 || v.height <= 0) return false;

    if (!d3d_tex_ || !srv_ || width_ != v.width || height_ != v.height) {
        if (srv_) { srv_->Release(); srv_ = nullptr; }
        if (d3d_tex_) { d3d_tex_->Release(); d3d_tex_ = nullptr; }

        D3D11_TEXTURE2D_DESC td{};
        td.Width          = UINT(v.width);
        td.Height         = UINT(v.height);
        td.MipLevels      = 1;
        td.ArraySize      = 1;
        td.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage          = D3D11_USAGE_DYNAMIC;
        td.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &d3d_tex_)) || !d3d_tex_) return false;
        if (FAILED(dev->CreateShaderResourceView(d3d_tex_, nullptr, &srv_)) || !srv_) {
            d3d_tex_->Release();
            d3d_tex_ = nullptr;
            return false;
        }
        width_  = v.width;
        height_ = v.height;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(d3d_tex_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) return false;
    const size_t row_bytes  = size_t(v.width) * 4u;
    const size_t src_stride = (v.stride > 0) ? size_t(v.stride) : row_bytes;
    auto* dst               = static_cast<uint8_t*>(mapped.pData);
    if (src_stride == size_t(mapped.RowPitch) && src_stride == row_bytes) {
        std::memcpy(dst, v.data, row_bytes * size_t(v.height));
    } else {
        for (int y = 0; y < v.height; ++y) {
            std::memcpy(dst + size_t(y) * size_t(mapped.RowPitch),
                        v.data + size_t(y) * src_stride, row_bytes);
        }
    }
    ctx->Unmap(d3d_tex_, 0);
    last_seq_  = v.frame_seq;
    has_frame_ = true;
    return true;
}
#endif

void PreviewTexture::clear() noexcept {
    has_frame_ = false;
    last_seq_  = 0;
}

void PreviewTexture::destroy() noexcept {
    if (tex_) {
        SDL_DestroyTexture(tex_);
        tex_ = nullptr;
    }
#if defined(_WIN32)
    if (srv_) { srv_->Release(); srv_ = nullptr; }
    if (d3d_tex_) { d3d_tex_->Release(); d3d_tex_ = nullptr; }
#endif
    width_     = 0;
    height_    = 0;
    last_seq_  = 0;
    has_frame_ = false;
}

}  // namespace lvs::ui
