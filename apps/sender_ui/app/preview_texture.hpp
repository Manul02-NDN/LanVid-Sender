#pragma once
// GPU streaming preview texture for each of the 9 physical camera slots (D3D11 on Windows, SDL_Renderer on POSIX).

#include <SDL3/SDL.h>
#include <imgui.h>
#include <cstdint>

#include "lanvid_sender/sender_engine.hpp"

#if defined(_WIN32)
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
#endif

namespace lvs::ui {

class PreviewTexture {
public:
    PreviewTexture() = default;
    ~PreviewTexture() { destroy(); }

    PreviewTexture(const PreviewTexture&) = delete;
    PreviewTexture& operator=(const PreviewTexture&) = delete;

    bool update_sdl(SDL_Renderer* renderer, lvs::SenderEngine& engine, int slot_index);
#if defined(_WIN32)
    bool update_d3d11(ID3D11Device* dev, ID3D11DeviceContext* ctx, lvs::SenderEngine& engine, int slot_index);
#endif

    void clear() noexcept;
    void destroy() noexcept;

    bool has_frame() const noexcept {
#if defined(_WIN32)
        if (has_frame_ && srv_ != nullptr) return true;
#endif
        return has_frame_ && tex_ != nullptr;
    }

    ImTextureID imgui_id() const noexcept {
#if defined(_WIN32)
        if (srv_ != nullptr) return reinterpret_cast<ImTextureID>(srv_);
#endif
        return reinterpret_cast<ImTextureID>(tex_);
    }

    int width() const noexcept { return width_; }
    int height() const noexcept { return height_; }
    uint64_t last_seq() const noexcept { return last_seq_; }

private:
    SDL_Texture* tex_ = nullptr;
#if defined(_WIN32)
    ID3D11Texture2D*          d3d_tex_ = nullptr;
    ID3D11ShaderResourceView* srv_     = nullptr;
#endif
    int      width_     = 0;
    int      height_    = 0;
    uint64_t last_seq_  = 0;
    bool     has_frame_ = false;
};

}  // namespace lvs::ui
