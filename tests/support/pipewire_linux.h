// A PipeWire daemon of its own for tests, and a program that shows pictures through it as a desktop does.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace ombra::test {

// No session manager runs on it: PictureSource links itself to whoever captures.
class TestPipeWire {
public:
    TestPipeWire();
    ~TestPipeWire();
    TestPipeWire(const TestPipeWire&) = delete;
    TestPipeWire& operator=(const TestPipeWire&) = delete;

    bool Running() const { return pid_ > 0; }  // false: PipeWire isn't installed here
    int  Connect() const;                      // a new connection, the caller's to close
    void Stop();

private:
    int         pid_ = -1;
    std::string folder_;
};

// Sends one picture, and another only when told: a desktop that stands still.
class PictureSource {
public:
    PictureSource(const TestPipeWire& daemon, uint32_t w, uint32_t h);
    ~PictureSource();  // the desktop ended the stream
    PictureSource(const PictureSource&) = delete;
    PictureSource& operator=(const PictureSource&) = delete;

    uint32_t Node() const;
    void     Show(uint32_t bgrx);              // the whole picture in that colour (0x00RRGGBB), its first pixel white
    void     Resize(uint32_t w, uint32_t h, uint32_t bgrx);
    // From now on: how the monitor is turned (SPA_META_TRANSFORMATION_*), and the part that is the picture (0: all).
    void     Place(uint32_t turn, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
    void     SendEmpty();                      // a buffer without a picture; returns once it is sent

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ombra::test
