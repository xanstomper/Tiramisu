// One background decode per selection. The worker never touches the D2D device.
namespace winter {
struct image {
  unsigned width=0, height=0;
  std::vector<unsigned char> bgra;
};
std::string path, custom_path, pending_path, selected_path;
uint64_t custom_stamp=0, pending_stamp=0, next_probe=0;
std::future<image> pending;
winrt::com_ptr<ID2D1Bitmap> wallpaper;
winrt::com_ptr<ID2D1RadialGradientBrush> halo;
bool attempted=false;

void release() {
  halo=nullptr;
  wallpaper=nullptr;
  attempted=false;
  selected_path.clear();
}

image decode(const std::string& name) {
  std::ifstream file(name,std::ios::binary | std::ios::ate);
  const std::streamoff length=file.tellg();
  if (!file || length<=0 || length>4*1024*1024) return {};
  std::vector<unsigned char> data(static_cast<size_t>(length));
  file.seekg(0);
  if (!file.read(reinterpret_cast<char*>(data.data()),data.size())) return {};
  int w=0,h=0,n=0;
  if (!stbi_info_from_memory(data.data(),int(data.size()),&w,&h,&n) ||
      w<=0 || h<=0 || w>2048 || h>1200) return {};
  std::unique_ptr<stbi_uc,decltype(&stbi_image_free)> rgba(
      stbi_load_from_memory(data.data(),int(data.size()),&w,&h,&n,4),stbi_image_free);
  if (!rgba) return {};
  image result{unsigned(w),unsigned(h),{}};
  result.bgra.assign(rgba.get(),rgba.get()+size_t(w)*h*4);
  for (size_t i=0;i<result.bgra.size();i+=4) std::swap(result.bgra[i],result.bgra[i+2]);
  return result;
}

void update(bool christmas,bool custom,uint64_t now) {
  const std::string* requested=custom?&custom_path:christmas?&path:nullptr;
  if (!requested && !attempted && !pending.valid()) return;
  if (!requested || *requested!=selected_path) {
    release();
    if(requested) selected_path=*requested;
    next_probe=custom_stamp=0;
  }
  if (custom && now>=next_probe) {
    next_probe=now+2000;
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    const uint64_t version=GetFileAttributesExA(custom_path.c_str(),GetFileExInfoStandard,&attrs)
        ? (uint64_t(attrs.ftLastWriteTime.dwHighDateTime)<<32)|attrs.ftLastWriteTime.dwLowDateTime : 0;
    if(custom_stamp!=version) {
      custom_stamp=version;
      attempted=false;
      if(!version) wallpaper=nullptr;
    }
  }
  try {
    if (requested && !attempted && !pending.valid() && !requested->empty()) {
      attempted=true;
      pending_path=*requested;
      pending_stamp=custom_stamp;
      pending=std::async(std::launch::async,decode,pending_path);
    }
    if (!pending.valid() || pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready) return;
    const auto pixels=pending.get();
    if (!requested || *requested!=pending_path) return;
    // Another upload can replace the JPEG while the worker is decoding it.
    if (custom && pending_stamp!=custom_stamp) {
      attempted=false;
      return;
    }
    attempted=true;
    if (!pixels.bgra.empty()) {
      const auto props=D2D1::BitmapProperties(D2D1::PixelFormat(
          DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_IGNORE));
      winrt::com_ptr<ID2D1Bitmap> next;
      if (SUCCEEDED(g_ctx->CreateBitmap(D2D1::SizeU(pixels.width,pixels.height),pixels.bgra.data(),
                          pixels.width*4,props,next.put()))) wallpaper=std::move(next);
    }
    if (!wallpaper) {
      if(christmas) log_line("dashboard: Christmas wallpaper unavailable");
      return;
    }
    if (!christmas || custom) return;
    // A single reusable falloff for the star and all nineteen bulbs.
    const D2D1_GRADIENT_STOP stops[]={
      {0,D2D1::ColorF(1.f,.91f,.56f,.88f)},
      {.26f,D2D1::ColorF(1.f,.77f,.30f,.47f)},
      {.62f,D2D1::ColorF(1.f,.67f,.16f,.12f)},
      {1,D2D1::ColorF(1.f,.57f,.11f,0.f)}};
    winrt::com_ptr<ID2D1GradientStopCollection> colors;
    if (SUCCEEDED(g_ctx->CreateGradientStopCollection(stops,4,colors.put())))
      g_ctx->CreateRadialGradientBrush(
          D2D1::RadialGradientBrushProperties({0,0},{0,0},1,1),colors.get(),halo.put());
  } catch (...) {
    attempted=true;
    log_line("dashboard: wallpaper decode failed");
  }
}

void draw() {
  if (!wallpaper) return;
  const auto bounds=D2D1::RectF(0,0,g_w,g_h);
  const auto size=wallpaper->GetSize();
  const auto crop=crop_art(size.width,size.height,g_w,g_h,50,50,false,0,0,0);
  const auto src=D2D1::RectF(crop.left,crop.top,crop.right,crop.bottom);
  g_ctx->DrawBitmap(wallpaper.get(),&bounds,style.brightness*.01f,D2D1_INTERPOLATION_MODE_LINEAR,&src);
}

void glow(float x,float y,float radius,float alpha) {
  if (!halo) return;
  const float r=sc(radius);
  halo->SetCenter({x,y});
  halo->SetRadiusX(r);
  halo->SetRadiusY(r);
  halo->SetOpacity(alpha);
  g_ctx->FillEllipse(D2D1_ELLIPSE{{x,y},r,r},halo.get());
}

void animate(float dt) {
  if (!wallpaper || !halo || !style.animate || motion::reduced() || !motion::focused) return;
  namespace fx=winter_motion;
  static float time=0;
  time=std::fmod(time+std::clamp(dt,0.f,.1f),fx::period);
  const float a=fx::angle(time);
  const float bright=style.brightness*.01f;
  auto* brush=g_br_white;
  const auto saved=brush->GetColor();
  const auto old_opacity=brush->GetOpacity();
  auto dot=[&](float x,float y,float radius,float alpha) {
    brush->SetOpacity(alpha*bright);
    g_ctx->FillEllipse(D2D1_ELLIPSE{{x,y},sc(radius),sc(radius)},brush);
  };
  // Lights sit behind the game art, never on top of a cover or title.
  brush->SetColor(D2D1::ColorF(1.f,.96f,.70f));
  for (int i=0;i<int(std::size(fx::bulbs));++i) {
    const auto pos=fx::bulbs[i];
    const float x=g_w*pos.x/1672.f,y=g_h*pos.y/941.f,k=fx::light(a,i);
    glow(x,y,16+k*10,k*bright);
    dot(x,y,4.3f,.92f*k);
  }
  const float x=g_w*fx::star.x/1672.f,y=g_h*fx::star.y/941.f;
  const float pulse=.5f+.5f*std::cos(3*a);
  glow(x,y,38+23*pulse,(.32f+.47f*pulse)*bright);
  brush->SetColor(D2D1::ColorF(1.f,.97f,.80f));
  brush->SetOpacity((.36f+.56f*pulse)*bright);
  const float ray=sc(9+15*pulse);
  g_ctx->DrawLine({x-ray,y},{x+ray,y},brush,sc(1.8f));
  g_ctx->DrawLine({x,y-ray},{x,y+ray},brush,sc(1.8f));
  dot(x,y,3.f+pulse*2,.86f);
  // A short, tapering streak above the tiles once per cycle.
  const float u=(time-2.f)/1.35f;
  if (u>0 && u<1) {
    for (int i=0;i<10;++i) {
      const float v=u-.021f*i;
      brush->SetOpacity((1-.1f*i)*std::sin(u*fx::tau*.5f)*bright);
      g_ctx->DrawLine({sx(840-340*v),sy(84+36*v)},
                      {sx(847.14f-340*v),sy(83.244f+36*v)},brush,sc(2.1f-.15f*i));
    }
  }
  brush->SetColor(D2D1::ColorF(.93f,.96f,1.f));
  for (int i=0;i<(g_last_gen_ui?60:125);++i) {
    const auto f=fx::snow(a,i);
    dot(sx(f.x),sy(f.y),f.radius,f.opacity);
  }
  brush->SetColor(saved);
  brush->SetOpacity(old_opacity);
}
} // namespace winter
