// macOS/Linux port: no splash video yet (splash_video.cpp plays it with
// Windows' Media Foundation). open() fails, so the menu shows the splash
// picture instead (splash_snicolast.png), as on a Windows without a media
// engine. TODO: AVFoundation on macOS
#include "splash_video.h"

struct SplashVideo::Impl {};

bool SplashVideo::open(const std::wstring&) { return false; }
void SplashVideo::close() {
    delete impl_;
    impl_ = nullptr;
}
void SplashVideo::play() {}
void SplashVideo::set_volume(float) {}
bool SplashVideo::failed() const { return true; }
bool SplashVideo::ended() const { return true; }
double SplashVideo::position() const { return 0; }
bool SplashVideo::size(int&, int&) const { return false; }
bool SplashVideo::frame(int, int, std::vector<uint32_t>&, bool) { return false; }
