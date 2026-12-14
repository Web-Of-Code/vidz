#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <map>
#include <string>
#include <tuple>

#include "timeline/project.h"

struct AVFrame;
class GpuDevice;

// Builds finished pictures on the GPU by drawing layers one over another. The preview
// and the export both use it, so that what is seen while editing is what gets saved.
class Compositor {
 public:
  explicit Compositor(GpuDevice& gpu);

  // Starts a new picture by clearing the target to black.
  void begin(ID3D11RenderTargetView* target, int width, int height);
  // mask, if given, is a saved background mask decoded for the same moment.
  void draw_video(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask = nullptr);
  void draw_text(const timeline::Layer& layer);
  void draw_image(const timeline::Layer& layer);

  // Writes a finished picture into the two planes of an encoder's NV12 surface.
  void convert_to_nv12(ID3D11ShaderResourceView* source, ID3D11RenderTargetView* luma, ID3D11RenderTargetView* chroma,
                       int width, int height);

 private:
  // The draw_* calls above wrap these. A layer with effects is first drawn alone into a
  // scratch picture, then the effect passes run, and the result is blended onto the target.
  void draw_video_with_effects(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask);
  void draw_text_with_effects(const timeline::Layer& layer);
  void draw_image_with_effects(const timeline::Layer& layer);
  // Shader transitions: the outgoing and incoming layers go into hold pictures, then get mixed.
  bool begin_transition_layer(const timeline::Layer& layer);
  void end_transition_layer(const timeline::Layer& layer);
  void hold_target(int which);
  void ensure_hold();
  void draw_video_impl(const AVFrame& frame, const timeline::Layer& layer, const AVFrame* mask);
  void draw_software_frame(const AVFrame& frame, const timeline::Layer& layer);
  void draw_text_impl(const timeline::Layer& layer);
  void draw_image_impl(const timeline::Layer& layer);
  void begin_effects();
  void finish_effects(const timeline::Layer& layer);
  void ensure_scratch();

  ID3D11ShaderResourceView* plane_view(ID3D11Texture2D* texture, UINT slice, int plane, DXGI_FORMAT format);
  // active_word is the caption word drawn in the highlight colour, or -1 for none.
  ID3D11ShaderResourceView* text_view(const timeline::TextStyle& style, int active_word);
  // adjust_colour applies the layer's brightness, contrast, saturation and warmth to a premultiplied picture.
  void draw_picture(ID3D11ShaderResourceView* picture, double width, double height, const timeline::Layer& layer,
                    bool adjust_colour = false);
  void set_common_state();

  GpuDevice& gpu_;
  ID3D11RenderTargetView* target_ = nullptr;
  int width_ = 0;
  int height_ = 0;

  Microsoft::WRL::ComPtr<ID3D11VertexShader> layer_vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> video_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> text_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> alpha_video_shader_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> convert_vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> luma_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> chroma_shader_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
  Microsoft::WRL::ComPtr<ID3D11BlendState> over_blend_;
  // One state per timeline::blend_catalogue() entry. Entry 0 is the same as over_blend_.
  Microsoft::WRL::ComPtr<ID3D11BlendState> blend_states_[4];
  // The blend mode for whatever is drawn straight onto the canvas. Passes into scratch or
  // hold pictures always use normal, so the mode applies once, when the finished layer lands.
  int blend_mode_ = 0;
  ID3D11RenderTargetView* canvas_target_ = nullptr;
  ID3D11BlendState* blend_state_for_target() const;
  Microsoft::WRL::ComPtr<ID3D11BlendState> replace_blend_;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
  Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_;

  std::map<std::tuple<ID3D11Texture2D*, UINT, int>, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> views_;
  std::map<std::string, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> text_views_;

  // Effect passes. Three canvas-sized pictures let a pass read one and write another.
  struct Scratch {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
  };
  Scratch scratch_[3];
  int scratch_width_ = 0;
  int scratch_height_ = 0;
  ID3D11RenderTargetView* real_target_ = nullptr;  // Where the finished effect layer goes.
  Microsoft::WRL::ComPtr<ID3D11Buffer> effect_constants_;
  std::map<std::string, Microsoft::WRL::ComPtr<ID3D11PixelShader>> effect_shaders_;

  // Transitions: pictures of the outgoing and incoming layers while they are being mixed.
  Scratch hold_[2];
  int hold_width_ = 0;
  int hold_height_ = 0;
  bool have_outgoing_ = false;
  ID3D11RenderTargetView* real_hold_target_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> transition_vertex_shader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> transition_shader_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> transition_constants_;

  // The latest picture from a software decoder, uploaded before each draw.
  Microsoft::WRL::ComPtr<ID3D11Texture2D> software_texture_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> software_view_;
  int software_width_ = 0;
  int software_height_ = 0;

  struct LoadedImage {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    int width = 0;
    int height = 0;
  };
  std::map<std::string, LoadedImage> images_;
};
