#pragma once


namespace softcam {
namespace sender {

using CameraHandle = void*;

CameraHandle    CreateCamera(int width, int height, float framerate = 60.0f);
void            DeleteCamera(CameraHandle camera);
void            SendFrame(CameraHandle camera, const void* image_bits);
void            SendFrameNow(CameraHandle camera, const void* image_bits);
bool            WaitForConnection(CameraHandle camera, float timeout = 0.0f);
bool            IsConnected(CameraHandle camera);
bool            GetReaderInfo(CameraHandle camera, unsigned* ms_since_read, unsigned* reader_version,
                              unsigned* generation, bool* connected);  // WVC 0.15

} //namespace sender
} //namespace softcam
