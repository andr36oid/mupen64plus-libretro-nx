#ifndef ColorBufferToRDRAM_H
#define ColorBufferToRDRAM_H

#include <memory>
#include <array>
#include <vector>
#include <Graphics/ObjectHandle.h>

namespace graphics {
	class ColorBufferReader;
}

struct CachedTexture;
struct FrameBuffer;

class ColorBufferToRDRAM
{
public:
	void init();
	void destroy();

	void copyToRDRAM(u32 _address, bool _sync);
	void copyChunkToRDRAM(u32 _startAddress);

	// A35 fork: for Paper Mario on the EGLImage reader (Android, threaded GL) the sync
	// copy at RDP full sync is queued and finished later: at the next display list,
	// the next copy, or when the buffer goes away. Dropped after a save state load.
	// Everything else goes to copyToRDRAM(_address, true) as before.
	void copyToRDRAMDeferred(u32 _address);
	void flushPending();
	void flushPendingFor(const FrameBuffer * _pBuffer);
	void dropPending();

	static ColorBufferToRDRAM & get();

private:
	ColorBufferToRDRAM();
	ColorBufferToRDRAM(const ColorBufferToRDRAM &) = delete;
	virtual ~ColorBufferToRDRAM();

	union RGBA {
		struct {
			u8 r, g, b, a;
		};
		u32 raw;
	};

	bool _prepareCopy(u32& _startAddress);

	void _copy(u32 _startAddress, u32 _endAddress, bool _sync, bool _restoreDrawBuffer = true);

	struct PendingCopy {
		bool active = false;
		FrameBuffer * pBuffer = nullptr;
		u32 startAddress = 0;
		u32 endAddress = 0;
	} m_pending;

	// Convert pixel from video memory to N64 buffer format.
	static u8 _RGBAtoR8(u8 _c, u32 x, u32 y);
	static u16 _RGBAtoRGBA16(u32 _c, u32 x, u32 y);
	static u32 _RGBAtoRGBA32(u32 _c, u32 x, u32 y);

	FrameBuffer * m_pCurFrameBuffer;

	static u32 m_blueNoiseIdx;
};

void copyWhiteToRDRAM(FrameBuffer * _pBuffer);

#endif // ColorBufferToRDRAM
