#include <assert.h>
#include <algorithm>

#include "ColorBufferToRDRAM.h"
#include "WriteToRDRAM.h"

#include <FrameBuffer.h>
#include <FrameBufferInfo.h>
#include <Config.h>
#include <N64.h>
#include <VI.h>
#include "Log.h"
#include "MemoryStatus.h"

#include <Graphics/Context.h>
#include <Graphics/Parameters.h>
#include <Graphics/ColorBufferReader.h>
#include <DisplayWindow.h>
#include "BlueNoiseTexture.h"
#include <Graphics/OpenGLContext/ThreadedOpenGl/opengl_Wrapper.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

using namespace graphics;

ColorBufferToRDRAM::ColorBufferToRDRAM()
	: m_pCurFrameBuffer(nullptr)
{
}

u32 ColorBufferToRDRAM::m_blueNoiseIdx = 0;

ColorBufferToRDRAM::~ColorBufferToRDRAM()
{
}

void ColorBufferToRDRAM::init()
{
}

void ColorBufferToRDRAM::destroy() {

}

bool ColorBufferToRDRAM::_prepareCopy(u32& _startAddress)
{
	if (VI.width == 0)
		return false;

	FrameBuffer * pBuffer = frameBufferList().findBuffer(_startAddress);
	if (pBuffer == nullptr || pBuffer->m_isOBScreen)
		return false;

	DisplayWindow & wnd = dwnd();
	const u32 curFrame = wnd.getBuffersSwapCount();

	_startAddress &= ~0xfff;
	if (_startAddress < pBuffer->m_startAddress)
		_startAddress = pBuffer->m_startAddress;

	const u32 numPixels = pBuffer->m_width * pBuffer->m_height;
	if (numPixels == 0)
		return false;

	const u32 stride = pBuffer->m_width << pBuffer->m_size >> 1;
	const u32 bufferHeight = cutHeight(_startAddress, pBuffer->m_height, stride);
	if (bufferHeight == 0)
		return false;

	CachedTexture* colorBufferTexture = pBuffer->getColorFbTexture();

	m_pCurFrameBuffer = pBuffer;

	ObjectHandle readBuffer;

	if (config.video.multisampling != 0) {
		m_pCurFrameBuffer->resolveMultisampledTexture();
		readBuffer = m_pCurFrameBuffer->m_resolveFBO;
	} else {
		readBuffer = m_pCurFrameBuffer->m_FBO;
	}

	if (!m_pCurFrameBuffer->isAuxiliary()) {
		u32 x0 = 0;
		u32 width;
		if (config.frameBufferEmulation.nativeResFactor == 0 && m_pCurFrameBuffer->m_scale != 1.0f) {
			const u32 screenWidth = wnd.getWidth();
			width = screenWidth;
			if (wnd.isAdjustScreen()) {
				width = static_cast<u32>(screenWidth*wnd.getAdjustScale());
				x0 = (screenWidth - width) / 2;
			}
		} else {
			width = m_pCurFrameBuffer->m_pTexture->width;
		}
		u32 height = (u32)(bufferHeight * m_pCurFrameBuffer->m_scale);

		CachedTexture * pInputTexture = m_pCurFrameBuffer->m_pTexture;
		GraphicsDrawer::BlitOrCopyRectParams blitParams;
		blitParams.srcX0 = x0;
		blitParams.srcY0 = 0;
		blitParams.srcX1 = x0 + width;
		blitParams.srcY1 = height;
		blitParams.srcWidth = pInputTexture->width;
		blitParams.srcHeight = pInputTexture->height;
		blitParams.dstX0 = 0;
		blitParams.dstY0 = 0;
		blitParams.dstX1 = m_pCurFrameBuffer->m_width;
		blitParams.dstY1 = bufferHeight;
		blitParams.dstWidth = colorBufferTexture->width;
		blitParams.dstHeight = colorBufferTexture->height;
		blitParams.filter = m_pCurFrameBuffer->m_scale == 1.0f ? textureParameters::FILTER_NEAREST : textureParameters::FILTER_LINEAR;
		blitParams.tex[0] = pInputTexture;
		blitParams.combiner = CombinerInfo::get().getTexrectDownscaleCopyProgram();
		blitParams.readBuffer = readBuffer;
		blitParams.drawBuffer = pBuffer->getColorFbFbo();
		blitParams.mask = blitMask::COLOR_BUFFER;
		wnd.getDrawer().blitOrCopyTexturedRect(blitParams);

		gfxContext.bindFramebuffer(bufferTarget::READ_FRAMEBUFFER, pBuffer->getColorFbFbo());
	} else {
		gfxContext.bindFramebuffer(bufferTarget::READ_FRAMEBUFFER, readBuffer);
	}

	return true;
}

u8 ColorBufferToRDRAM::_RGBAtoR8(u8 _c, u32 x, u32 y) {
	return _c;
}

u16 ColorBufferToRDRAM::_RGBAtoRGBA16(u32 _c, u32 x, u32 y) {
	// Precalculated 4x4 bayer matrix values for 5Bit
	static const s32 thresholdMapBayer[4][4] = {
		{ -4, 2, -3, 4 },
		{ 0, -2, 2, -1 },
		{ -3, 3, -4, 3 },
		{ 1, -1, 1, -2 }
	};

	// Precalculated 4x4 magic square matrix values for 5Bit
	static const s32 thresholdMapMagicSquare[4][4] = {
		{ -4, 2, 2, -1 },
		{ 3, -2, -3, 1 },
		{ -3, 0, 4, -2 },
		{ 3, -1, -4, 1 }
	};

	union RGBA c;
	c.raw = _c;

	if (config.generalEmulation.enableDitheringPattern == 0 || config.frameBufferEmulation.nativeResFactor != 1) {
		// Apply color dithering
		switch (config.generalEmulation.rdramImageDitheringMode) {
		case Config::BufferDitheringMode::bdmBayer:
		case Config::BufferDitheringMode::bdmMagicSquare:
		{
			s32 threshold = config.generalEmulation.rdramImageDitheringMode == Config::BufferDitheringMode::bdmBayer ?
				thresholdMapBayer[x & 3][y & 3] :
				thresholdMapMagicSquare[x & 3][y & 3];
			c.r = (u8)std::max(std::min((s32)c.r + threshold, 255), 0);
			c.g = (u8)std::max(std::min((s32)c.g + threshold, 255), 0);
			c.b = (u8)std::max(std::min((s32)c.b + threshold, 255), 0);
		}
		break;
		case Config::BufferDitheringMode::bdmBlueNoise:
		{
			const BlueNoiseItem& threshold = blueNoiseTex[m_blueNoiseIdx & 7][x & 63][y & 63];
			c.r = (u8)std::max(std::min((s32)c.r + threshold.r, 255), 0);
			c.g = (u8)std::max(std::min((s32)c.g + threshold.g, 255), 0);
			c.b = (u8)std::max(std::min((s32)c.b + threshold.b, 255), 0);
		}
		break;
		}
	}

	if ((config.generalEmulation.hacks & hack_paper_mario_subscreen) != 0 && c.b > 0x00 && c.b <= 0xFB)
		// Paper Mario subscreen fix
		c.b += 0x04;

	return ((c.r >> 3) << 11) | ((c.g >> 3) << 6) | ((c.b >> 3) << 1) | (c.a == 0 ? 0 : 1);
}

// A35 fork: true when _RGBAtoRGBA16 leaves r, g and b alone (no RDRAM image dithering).
static bool rgba16NoDither()
{
	if (config.generalEmulation.enableDitheringPattern != 0 && config.frameBufferEmulation.nativeResFactor == 1)
		return true;
	const u32 mode = config.generalEmulation.rdramImageDitheringMode;
	return mode != Config::BufferDitheringMode::bdmBayer &&
		mode != Config::BufferDitheringMode::bdmMagicSquare &&
		mode != Config::BufferDitheringMode::bdmBlueNoise;
}

// A35 fork: n pixels of RGBA8 to RGBA5551 without dithering, written as the N64
// sees halfwords (index ^ 1). dst points at an even halfword index. Same result
// as _RGBAtoRGBA16 per pixel; Paper Mario games use it at full frame size on
// every RDP full sync, so it runs 16 pixels a step with NEON on arm64.
static void rgba16RowNoDither(const u32 * src, u16 * dst, u32 n, bool pmHack)
{
	u32 x = 0;
#if defined(__aarch64__)
	const uint8x16_t four = vdupq_n_u8(pmHack ? 4 : 0);
	const uint8x16_t bmax = vdupq_n_u8(0xFB);
	const uint16x8_t top5 = vdupq_n_u16(0xF800);
	for (; x + 16 <= n; x += 16) {
		const uint8x16x4_t p = vld4q_u8(reinterpret_cast<const u8*>(src + x));
		// Paper Mario subscreen fix: b += 4 when 0 < b <= 0xFB
		const uint8x16_t bAdd = vandq_u8(vandq_u8(vtstq_u8(p.val[2], p.val[2]), vcleq_u8(p.val[2], bmax)), four);
		const uint8x16_t b = vaddq_u8(p.val[2], bAdd);
		const uint8x16_t a = vtstq_u8(p.val[3], p.val[3]);
		uint16x8_t lo = vandq_u16(vshll_n_u8(vget_low_u8(p.val[0]), 8), top5);
		lo = vsriq_n_u16(lo, vshll_n_u8(vget_low_u8(p.val[1]), 8), 5);
		lo = vsriq_n_u16(lo, vshll_n_u8(vget_low_u8(b), 8), 10);
		lo = vsriq_n_u16(lo, vshll_n_u8(vget_low_u8(a), 8), 15);
		uint16x8_t hi = vandq_u16(vshll_n_u8(vget_high_u8(p.val[0]), 8), top5);
		hi = vsriq_n_u16(hi, vshll_n_u8(vget_high_u8(p.val[1]), 8), 5);
		hi = vsriq_n_u16(hi, vshll_n_u8(vget_high_u8(b), 8), 10);
		hi = vsriq_n_u16(hi, vshll_n_u8(vget_high_u8(a), 8), 15);
		vst1q_u16(dst + x, vrev32q_u16(lo));
		vst1q_u16(dst + x + 8, vrev32q_u16(hi));
	}
#endif
	for (; x < n; ++x) {
		const u32 c = src[x];
		const u32 r = c & 0xFF, g = (c >> 8) & 0xFF, a = c >> 24;
		u32 b = (c >> 16) & 0xFF;
		if (pmHack && b > 0x00 && b <= 0xFB)
			b += 0x04;
		dst[x ^ 1] = (u16)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (a == 0 ? 0 : 1));
	}
}

// A35 fork: writeToRdram<u32, u16> with _RGBAtoRGBA16, dummyTester and xor 1, for the
// no-dithering case. Rows whose destination starts on an odd halfword use the
// generic converter.
static void writeToRdram16NoDither(const u32 * _src, u16 * _dst, u32 _width, u32 _height, u32 _numPixels,
	u32 _startAddress, u32 _bufferAddress, u32 _bufferSize, u16(*converter)(u32, u32, u32))
{
	const bool pmHack = (config.generalEmulation.hacks & hack_paper_mario_subscreen) != 0;
	u32 chunkStart = ((_startAddress - _bufferAddress) >> (_bufferSize - 1)) % _width;
	if (chunkStart % 2 != 0) {
		--chunkStart;
		--_dst;
		++_numPixels;
	}

	u32 numStored = 0;
	u32 y = 0;
	if (chunkStart > 0) {
		for (u32 x = chunkStart; x < _width; ++x) {
			_dst[numStored ^ 1] = converter(_src[x], x, y);
			++numStored;
		}
		++y;
		_dst += numStored;
	}

	u32 dsty = 0;
	for (; y < _height && numStored < _numPixels; ++y, ++dsty) {
		u32 n = std::min(_width, _numPixels - numStored);
		const u32 base = dsty * _width;
		const u32 * s = _src + y * _width;
		if ((base & 1) == 0) {
			rgba16RowNoDither(s, _dst + base, n, pmHack);
		} else {
			for (u32 x = 0; x < n; ++x)
				_dst[(x + base) ^ 1] = converter(s[x], x, y);
		}
		numStored += n;
	}
}

u32 ColorBufferToRDRAM::_RGBAtoRGBA32(u32 _c, u32 x, u32 y) {
	RGBA c;
	c.raw = _c;
	return (c.r << 24) | (c.g << 16) | (c.b << 8) | c.a;
}

void ColorBufferToRDRAM::_copy(u32 _startAddress, u32 _endAddress, bool _sync, bool _restoreDrawBuffer)
{
	const u32 stride = m_pCurFrameBuffer->m_width << m_pCurFrameBuffer->m_size >> 1;
	const u32 max_height = std::min((u32)VI_GetMaxBufferHeight(m_pCurFrameBuffer->m_width), cutHeight(_startAddress, m_pCurFrameBuffer->m_height, stride));

	u32 numPixels = (_endAddress - _startAddress) >> (m_pCurFrameBuffer->m_size - 1);
	if (numPixels / m_pCurFrameBuffer->m_width > max_height) {
		_endAddress = _startAddress + (max_height * stride);
		numPixels = (_endAddress - _startAddress) >> (m_pCurFrameBuffer->m_size - 1);
	}

	const u32 width = m_pCurFrameBuffer->m_width;
	const s32 x0 = 0;
	const s32 y0 = (_startAddress - m_pCurFrameBuffer->m_startAddress) / stride;
	const u32 y1 = (_endAddress - m_pCurFrameBuffer->m_startAddress) / stride;
	const u32 height = std::min(max_height, 1u + y1 - y0);

#ifdef N64A35_STATS
	extern volatile long long n64_rdcopy_read_ns, n64_rdcopy_conv_ns; extern volatile unsigned n64_rdcopy_count;
	struct timespec n64t0, n64t1, n64t2; clock_gettime(CLOCK_MONOTONIC, &n64t0);
#endif
	const u8* pPixels = m_pCurFrameBuffer->readPixels(x0, y0, width, height, m_pCurFrameBuffer->m_size, _sync);
#ifdef N64A35_STATS
	clock_gettime(CLOCK_MONOTONIC, &n64t1);
#endif
	if (_restoreDrawBuffer)
		frameBufferList().setCurrentDrawBuffer();
	if (pPixels == nullptr)
		return;

	if (m_pCurFrameBuffer->m_size == G_IM_SIZ_32b) {
		u32 *ptr_src = (u32*)pPixels;
		u32 *ptr_dst = (u32*)(RDRAM + _startAddress);
		writeToRdram<u32, u32>(ptr_src, ptr_dst, &ColorBufferToRDRAM::_RGBAtoRGBA32, valueTester<u32, 0>, 0, width, height, numPixels, _startAddress, m_pCurFrameBuffer->m_startAddress, m_pCurFrameBuffer->m_size);
	} else if (m_pCurFrameBuffer->m_size == G_IM_SIZ_16b) {
		u32 *ptr_src = (u32*)pPixels;
		u16 *ptr_dst = (u16*)(RDRAM + _startAddress);
		m_blueNoiseIdx++;
		if (gDP.m_subscreen) {
			copyWhiteToRDRAM(m_pCurFrameBuffer);
			gDP.m_subscreen = false;
		}
#ifndef N64A35_NO_RGBA16_FAST
		else if (rgba16NoDither())
			writeToRdram16NoDither(ptr_src, ptr_dst, width, height, numPixels, _startAddress, m_pCurFrameBuffer->m_startAddress, m_pCurFrameBuffer->m_size, &ColorBufferToRDRAM::_RGBAtoRGBA16);
#endif
		else
			writeToRdram<u32, u16>(ptr_src, ptr_dst, &ColorBufferToRDRAM::_RGBAtoRGBA16, dummyTester<u32>, 1, width, height, numPixels, _startAddress, m_pCurFrameBuffer->m_startAddress, m_pCurFrameBuffer->m_size);
	} else if (m_pCurFrameBuffer->m_size == G_IM_SIZ_8b) {
		u8 *ptr_src = (u8*)pPixels;
		u8 *ptr_dst = RDRAM + _startAddress;
		writeToRdram<u8, u8>(ptr_src, ptr_dst, &ColorBufferToRDRAM::_RGBAtoR8, dummyTester<u8>, 3, width, height, numPixels, _startAddress, m_pCurFrameBuffer->m_startAddress, m_pCurFrameBuffer->m_size);
	}

#ifdef N64A35_STATS
	clock_gettime(CLOCK_MONOTONIC, &n64t2);
	n64_rdcopy_read_ns += (n64t1.tv_sec - n64t0.tv_sec) * 1000000000LL + (n64t1.tv_nsec - n64t0.tv_nsec);
	n64_rdcopy_conv_ns += (n64t2.tv_sec - n64t1.tv_sec) * 1000000000LL + (n64t2.tv_nsec - n64t1.tv_nsec);
	n64_rdcopy_count++;
#endif
	m_pCurFrameBuffer->m_copiedToRdram = true;
	m_pCurFrameBuffer->copyRdram();

	m_pCurFrameBuffer->cleanUp();

	gDP.changed |= CHANGED_SCISSOR;
}

void ColorBufferToRDRAM::copyToRDRAM(u32 _address, bool _sync)
{
	flushPending();
	if (!isMemoryWritable(RDRAM + _address, gDP.colorImage.width << gDP.colorImage.size >> 1))
		return;
	if (!_prepareCopy(_address))
		return;
	if (config.frameBufferEmulation.copyToRDRAM == Config::CopyToRDRAM::ctDisable && config.frameBufferEmulation.fbInfoDisabled != 0)
		return;

	const u32 numBytes = (m_pCurFrameBuffer->m_width*m_pCurFrameBuffer->m_height) << m_pCurFrameBuffer->m_size >> 1;
	_copy(m_pCurFrameBuffer->m_startAddress, m_pCurFrameBuffer->m_startAddress + numBytes, _sync);
}

void ColorBufferToRDRAM::copyChunkToRDRAM(u32 _startAddress)
{
	flushPending();
	const u32 endAddress = (_startAddress & ~0xfff) + 0x1000;

	if (!isMemoryWritable(RDRAM + _startAddress, endAddress - _startAddress))
		return;
	if (!_prepareCopy(_startAddress))
		return;
	_copy(_startAddress, endAddress, true);
}


void ColorBufferToRDRAM::copyToRDRAMDeferred(u32 _address)
{
	flushPending();
#ifndef N64A35_NO_DEFERRED_COPY
	// Only the EGLImage reader can read the colour buffer later without glReadPixels.
	// Only for Paper Mario (and Mario Story), where the pictures were checked; other
	// games that force the sync copy, such as Pokemon Snap, read the buffer with the CPU.
	if (Context::EglImage && (config.generalEmulation.hacks & hack_paper_mario_subscreen) != 0) {
		if (!isMemoryWritable(RDRAM + _address, gDP.colorImage.width << gDP.colorImage.size >> 1))
			return;
		if (!_prepareCopy(_address))
			return;
		if (config.frameBufferEmulation.copyToRDRAM == Config::CopyToRDRAM::ctDisable && config.frameBufferEmulation.fbInfoDisabled != 0)
			return;
		const u32 numBytes = (m_pCurFrameBuffer->m_width*m_pCurFrameBuffer->m_height) << m_pCurFrameBuffer->m_size >> 1;
		const u32 startAddress = m_pCurFrameBuffer->m_startAddress;
		if (opengl::FunctionWrapper::readbackFenceIssue()) {
			frameBufferList().setCurrentDrawBuffer();
			m_pending.pBuffer = m_pCurFrameBuffer;
			m_pending.startAddress = startAddress;
			m_pending.endAddress = startAddress + numBytes;
			m_pending.active = true;
#ifdef N64A35_STATS
			{ extern volatile long long n64_rdcopy_issue_ns; struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); n64_rdcopy_issue_ns = t.tv_sec * 1000000000LL + t.tv_nsec; }
#endif
		} else {
			_copy(startAddress, startAddress + numBytes, true);
		}
		return;
	}
#endif
	copyToRDRAM(_address, true);
}

void ColorBufferToRDRAM::flushPending()
{
	if (!m_pending.active)
		return;
	m_pending.active = false;
#ifdef N64A35_STATS
	{ extern volatile unsigned n64_flush_site[4]; extern volatile int n64_flush_cur; n64_flush_site[n64_flush_cur & 3]++; }
	extern volatile long long n64_rdcopy_read_ns, n64_rdcopy_issue_ns, n64_rdcopy_gap_ns, n64_rdcopy_fence_ns;
	struct timespec n64w0, n64w1; clock_gettime(CLOCK_MONOTONIC, &n64w0);
	n64_rdcopy_gap_ns += n64w0.tv_sec * 1000000000LL + n64w0.tv_nsec - n64_rdcopy_issue_ns;
#endif
	const bool ready = opengl::FunctionWrapper::readbackFenceWait();
#ifdef N64A35_STATS
	clock_gettime(CLOCK_MONOTONIC, &n64w1);
	n64_rdcopy_fence_ns += (n64w1.tv_sec - n64w0.tv_sec) * 1000000000LL + (n64w1.tv_nsec - n64w0.tv_nsec);
#endif
	if (!ready)
		return;
	m_pCurFrameBuffer = m_pending.pBuffer;
	// The colour buffer texture is backed by an AHardwareBuffer; with the fence
	// passed, the unsynced read locks it and reads what the blit wrote.
	_copy(m_pending.startAddress, m_pending.endAddress, false, false);
}

void ColorBufferToRDRAM::dropPending()
{
	if (!m_pending.active)
		return;
	m_pending.active = false;
	opengl::FunctionWrapper::readbackFenceCancel();
}

void ColorBufferToRDRAM::flushPendingFor(const FrameBuffer * _pBuffer)
{
	if (m_pending.active && m_pending.pBuffer == _pBuffer)
		flushPending();
}

ColorBufferToRDRAM & ColorBufferToRDRAM::get()
{
	static ColorBufferToRDRAM cbCopy;
	return cbCopy;
}

void copyWhiteToRDRAM(FrameBuffer * _pBuffer)
{
	if (_pBuffer->m_size == G_IM_SIZ_32b) {
		u32 *ptr_dst = (u32*)(RDRAM + _pBuffer->m_startAddress);

		for (u32 y = 0; y < VI.height; ++y) {
			for (u32 x = 0; x < VI.width; ++x)
				ptr_dst[x + y*VI.width] = 0xFFFFFFFF;
		}
	} else {
		u16 *ptr_dst = (u16*)(RDRAM + _pBuffer->m_startAddress);

		for (u32 y = 0; y < VI.height; ++y) {
			for (u32 x = 0; x < VI.width; ++x) {
				ptr_dst[(x + y*VI.width) ^ 1] = 0xFFFF;
			}
		}
	}
	_pBuffer->m_copiedToRdram = true;
	_pBuffer->copyRdram();
}
