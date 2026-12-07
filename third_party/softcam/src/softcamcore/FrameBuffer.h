#pragma once

#include <cstdint>
#include <cstddef>
#include "Misc.h"
#include "Watchdog.h"


namespace softcam {


using std::uint64_t;
using std::uint32_t;
using std::uint16_t;


/// Shared frame buffer between processes (sender and receiver)
class FrameBuffer
{
 public:
    static FrameBuffer create(
                        int             width,
                        int             height,
                        float           framerate = 0.0f);
    static FrameBuffer open();
    static FrameBuffer none();   // WVC 0.14: an empty one (no shared memory held)

    FrameBuffer& operator =(const FrameBuffer&);
    explicit operator bool() const { return handle() != nullptr; }

    void*           handle() const;
    int             width() const;
    int             height() const;
    float           framerate() const;
    uint64_t        frameCounter() const;
    bool            active() const;
    bool            connected() const;
    // WVC 0.15 (0 / false for a block made by an older sender)
    uint32_t        generation() const;
    bool            readerInfo(uint32_t* out_ms_since_read, uint32_t* out_reader_version) const;

    void            deactivate();
    void            write(const void* image_bits);
    void            transferToDIB(void* image_bits, uint64_t* out_frame_counter);
    // WVC: the sender's picture fitted (keeping proportions, black bars) into a DIB of another size
    void            transferToDIBScaled(void* image_bits, int dst_width, int dst_height, uint64_t* out_frame_counter);
    // WVC 0.14: the same into a rectangle (top-down coordinates) of a bottom-up RGB24 DIB with any stride;
    // the rectangle is cleared to black around the picture, the rest of the DIB is not touched
    void            transferToDIBRect(void* image_bits, int dst_stride, int dst_rows,
                                      int rx, int ry, int rw, int rh, uint64_t* out_frame_counter);
    bool            waitForNewFrame(uint64_t frame_counter, float time_out = 0.5f);

    void            release();

    static constexpr float WATCHDOG_HEARTBEAT_INTERVAL = 0.02f;
    static constexpr float WATCHDOG_MONITOR_INTERVAL = 0.02f;
    static constexpr float WATCHDOG_TIMEOUT = 0.5f;

 public:
    struct Header;

 private:

    mutable NamedMutex      m_mutex;
    SharedMemory            m_shmem;
    Watchdog                m_sender_watchdog;
    Watchdog                m_receiver_watchdog;

    explicit FrameBuffer(const char* mutex_name) : m_mutex(mutex_name) {}

    Header*         header();
    const Header*   header() const;

    static bool     checkDimensions(
                        int width,
                        int height);
    static uint32_t calcMemorySize(
                        uint16_t width,
                        uint16_t height);
};


} //namespace softcam
