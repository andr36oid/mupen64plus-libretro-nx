#include "opengl_Wrapper.h"
#include "opengl_WrappedFunctions.h"
#include "opengl_Bench.h"
#include "Graphics/OpenGLContext/GLFunctions.h"
#include <memory>
#include <set>
#include <mutex>
#include <condition_variable>
#include <chrono>
#if defined(EGL) && defined(OS_ANDROID)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif

extern "C" {
	extern void context_reset();
	bool threaded_gl_safe_shutdown = false;

	void gln64_thr_gl_invoke_command_loop()
	{
		opengl::FunctionWrapper::commandLoop();
	}
}

#ifdef N64A35_PGO_GEN
extern "C" { int __llvm_profile_write_file(void); void __llvm_profile_set_filename(const char *); }
#endif
namespace opengl {
#ifdef N64A35_STATS
	static const char* n64c_names[512]; static unsigned n64c_count[512]; static int n64c_n;
	int n64cnt_register(const char* n){ n64c_names[n64c_n]=n; return n64c_n++; }
	void n64cnt_hit(int i){ n64c_count[i]++; }
	volatile long long n64_glthread_ns;
}
volatile long long n64_rdcopy_read_ns, n64_rdcopy_conv_ns, n64_rdcopy_issue_ns, n64_rdcopy_gap_ns, n64_rdcopy_fence_ns; volatile unsigned n64_rdcopy_count;
extern volatile unsigned n64_flush_site[4]; volatile unsigned n64_vi_cfb;
namespace opengl {
	extern "C" unsigned n64_tex_count;
	static long long n64_now(clockid_t c){ struct timespec t; clock_gettime(c,&t); return t.tv_sec*1000000000LL+t.tv_nsec; }
	void n64cnt_frame(){ static int f; static long long e0,g0,w0; if(++f<100) return; f=0; char buf[1024]; int o=0;
		long long e=n64_now(CLOCK_THREAD_CPUTIME_ID), g=n64_glthread_ns, w=n64_now(CLOCK_MONOTONIC);
		if(w0) __android_log_print(ANDROID_LOG_WARN,"n64gl","cost per frame: emu %.2f ms gl %.2f ms wall %.2f ms textures %u", (e-e0)/1e8,(g-g0)/1e8,(w-w0)/1e8, n64_tex_count);
		e0=e; g0=g; w0=w;
		__android_log_print(ANDROID_LOG_WARN,"n64gl","rdram copy per frame: %.2f copies read %.2f ms convert %.2f ms", n64_rdcopy_count/100.0, n64_rdcopy_read_ns/1e8, n64_rdcopy_conv_ns/1e8);
		__android_log_print(ANDROID_LOG_WARN,"n64gl","deferred: gap %.2f ms fence wait %.2f ms flush at dlist %u rdp %u vi %u other %u; VI saw CPU fb write %u", n64_rdcopy_gap_ns/1e8, n64_rdcopy_fence_ns/1e8, n64_flush_site[0], n64_flush_site[1], n64_flush_site[2], n64_flush_site[3], n64_vi_cfb); n64_vi_cfb=0;
		n64_rdcopy_count=0; n64_rdcopy_read_ns=0; n64_rdcopy_conv_ns=0; n64_rdcopy_gap_ns=0; n64_rdcopy_fence_ns=0; n64_flush_site[0]=n64_flush_site[1]=n64_flush_site[2]=n64_flush_site[3]=0;
		for(int i=0;i<n64c_n;i++){ if(n64c_count[i]>=100){ const char* n=strstr(n64c_names[i],"opengl::"); n=n?n+8:n64c_names[i]; const char* e=strstr(n,"::get"); int l=e?(int)(e-n):20; o+=snprintf(buf+o,sizeof(buf)-o,"%.*s=%u ",l,n,n64c_count[i]/100); if(o>900) break;} n64c_count[i]=0; }
		__android_log_print(ANDROID_LOG_WARN,"n64gl","per frame: %s",buf); }
#endif


	bool FunctionWrapper::m_threaded_wrapper = false;
	bool FunctionWrapper::m_shutdown = false;
	int FunctionWrapper::m_swapBuffersQueued = 0;
	bool FunctionWrapper::m_fastVertexAttributes = false;
	std::thread FunctionWrapper::m_commandExecutionThread;
	std::mutex FunctionWrapper::m_condvarMutex;
	std::condition_variable FunctionWrapper::m_condition;
#if defined(GL_DEBUG) && defined(GL_PROFILE)
	std::map<std::string, FunctionWrapper::FunctionProfilingData> FunctionWrapper::m_functionProfiling;
	std::chrono::time_point<std::chrono::high_resolution_clock> FunctionWrapper::m_lastProfilingOutput;
#endif
	// Both queues borrow commands. Construct the owner first so it outlives
	// both queues, including context resets and game restarts. On unload the
	// frontend pumps commandLoop through ShutdownCommand and joins the producer.
	OpenGlCommandPool OpenGlCommandPool::s_pool;
	BlockingReaderWriterQueue<OpenGlCommand *> FunctionWrapper::m_commandQueue;
	BlockingReaderWriterQueue<OpenGlCommand *> FunctionWrapper::m_commandQueueHighPriority;


	// Texture names made ahead of time on the GL thread, so a texture cache miss
	// does not wait for a synced glGenTextures round trip. Producer: GL thread.
	// Consumer: emu thread. Single producer, single consumer.
	static ReaderWriterQueue<GLuint> s_texNamePool(256);
	static std::atomic<bool> s_texNameRefillQueued(false);
	static const int TEX_NAME_REFILL = 64;
	static const size_t TEX_NAME_LOW = 16;

	class GlTexNamePoolRefillCommand : public OpenGlCommand
	{
	public:
		GlTexNamePoolRefillCommand() :
			OpenGlCommand(false, false, "texNamePoolRefill")
		{
		}

		static OpenGlCommand *get()
		{
			static int poolId = OpenGlCommandPool::get().getNextAvailablePool();
			return getFromPool<GlTexNamePoolRefillCommand>(poolId);
		}

		void commandToExecute() override
		{
			GLuint names[TEX_NAME_REFILL];
			ptrGenTextures(TEX_NAME_REFILL, names);
			for (int i = 0; i < TEX_NAME_REFILL; ++i)
				s_texNamePool.enqueue(names[i]);
			s_texNameRefillQueued.store(false, std::memory_order_release);
		}
	};

	static void texNamePoolDrop()
	{
		GLuint name;
		while (s_texNamePool.try_dequeue(name)) {}
		s_texNameRefillQueued.store(false, std::memory_order_release);
	}

	void FunctionWrapper::executeCommand(OpenGlCommand *_command)
	{
#if !defined(GL_DEBUG)
		m_commandQueue.enqueue(_command);
		_command->waitOnCommand();
#elif !defined(GL_PROFILE)
		_command->performCommandSingleThreaded();
#else
		auto callStartTime = std::chrono::high_resolution_clock::now();
		_command->performCommandSingleThreaded();
		std::chrono::duration<double> callDuration = std::chrono::high_resolution_clock::now() - callStartTime;

		++m_functionProfiling[_command->getFunctionName()].m_callCount;
		m_functionProfiling[_command->getFunctionName()].m_totalTime += callDuration.count();

		logProfilingData();
#endif
	}

	void FunctionWrapper::executePriorityCommand(OpenGlCommand *_command)
	{
#if !defined(GL_DEBUG)
		m_commandQueueHighPriority.enqueue(_command);
		m_commandQueue.enqueue(nullptr);
		_command->waitOnCommand();
#elif !defined(GL_PROFILE)
                _command->performCommandSingleThreaded();
#else
		auto callStartTime = std::chrono::high_resolution_clock::now();
		_command->performCommandSingleThreaded();
		std::chrono::duration<double> callDuration = std::chrono::high_resolution_clock::now() - callStartTime;

		++m_functionProfiling[_command->getFunctionName()].m_callCount;
		m_functionProfiling[_command->getFunctionName()].m_totalTime += callDuration.count();

		logProfilingData();
#endif
	}

	void FunctionWrapper::commandLoop()
	{
		bool timeToShutdown = false;
		threaded_gl_safe_shutdown = false;
        
		while (!timeToShutdown) {
			OpenGlCommand *command;

			if (m_commandQueueHighPriority.peek() != nullptr) {
				while (m_commandQueueHighPriority.try_dequeue(command)) {
					command->performCommand();
				}
			} else {
				if (m_commandQueue.wait_dequeue_timed(command, std::chrono::milliseconds(10)) && command != nullptr) {
					command->performCommand();
					timeToShutdown = command->isTimeToShutdown();
				}
			}
			if(!retro_savestate_complete)
			{				
				// Yield to frontend
				co_switch(retro_thread);
			}
		}
		
		// Return
		threaded_gl_safe_shutdown = true;
		co_switch(retro_thread);
	}

#if defined(GL_DEBUG) && defined(GL_PROFILE)
	void FunctionWrapper::logProfilingData()
	{
		std::chrono::duration<double> timeSinceLastOutput = std::chrono::high_resolution_clock::now() - m_lastProfilingOutput;

		static const double profilingOutputInterval = 10.0;
		if (timeSinceLastOutput.count() > profilingOutputInterval) {

			// Declaring the type of Predicate that accepts 2 pairs and return a bool
			typedef std::function<bool(std::pair<std::string, FunctionProfilingData>, std::pair<std::string, FunctionProfilingData>)> Comparator;

			// Defining a lambda function to compare two pairs. It will compare two pairs using second field
			Comparator compFunctor =
					[](std::pair<std::string, FunctionProfilingData> elem1, std::pair<std::string, FunctionProfilingData> elem2)
					{
						return elem1.second.m_totalTime > elem2.second.m_totalTime;
					};
			std::set<std::pair<std::string, FunctionProfilingData>, Comparator> functionSet(m_functionProfiling.begin(), m_functionProfiling.end(), compFunctor);

			LOG(LOG_ERROR, "Profiling output");
			for ( auto element : functionSet ) {
				std::stringstream output;
				output << element.first << ": call_count=" << element.second.m_callCount
					   << " duration=" << element.second.m_totalTime
					   << " average_per_call=" << element.second.m_totalTime/element.second.m_callCount;
				LOG(LOG_ERROR, output.str().c_str());
			}

			m_functionProfiling.clear();
			m_lastProfilingOutput = std::chrono::high_resolution_clock::now();
		}
	}
#endif

#if defined(EGL) && defined(OS_ANDROID)
	// A35 fork: one readback fence at a time (ColorBufferToRDRAM completes the
	// previous copy before it queues the next one).
	static struct {
		std::mutex mutex;
		std::condition_variable cv;
		unsigned gen = 0;
		bool done = false;
		EGLDisplay dpy = EGL_NO_DISPLAY;
		EGLSyncKHR sync = EGL_NO_SYNC_KHR;
	} s_readback;

	class ReadbackFenceCommand : public OpenGlCommand
	{
	public:
		ReadbackFenceCommand() :
			OpenGlCommand(false, false, "readbackFence")
		{
		}

		static OpenGlCommand *get(unsigned _gen)
		{
			static int poolId = OpenGlCommandPool::get().getNextAvailablePool();
			auto ptr = getFromPool<ReadbackFenceCommand>(poolId);
			ptr->m_gen = _gen;
			return ptr;
		}

		void commandToExecute() override
		{
			EGLDisplay dpy = eglGetCurrentDisplay();
			EGLSyncKHR sync = EGL_NO_SYNC_KHR;
			if (dpy != EGL_NO_DISPLAY)
				sync = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, nullptr);
			if (sync == EGL_NO_SYNC_KHR)
				ptrFinish();
			else
				ptrFlush();
			std::lock_guard<std::mutex> lock(s_readback.mutex);
			if (m_gen != s_readback.gen) {
				if (sync != EGL_NO_SYNC_KHR)
					eglDestroySyncKHR(dpy, sync);
				return;
			}
			s_readback.dpy = dpy;
			s_readback.sync = sync;
			s_readback.done = true;
			s_readback.cv.notify_one();
		}

	private:
		unsigned m_gen = 0;
	};

	bool FunctionWrapper::readbackFenceIssue()
	{
		if (!m_threaded_wrapper || m_shutdown)
			return false;
		unsigned gen;
		readbackFenceCancel();
		{
			std::lock_guard<std::mutex> lock(s_readback.mutex);
			gen = s_readback.gen;
		}
		BENCH_GL();
		executeCommand(ReadbackFenceCommand::get(gen));
		return true;
	}

	void FunctionWrapper::readbackFenceCancel()
	{
		std::lock_guard<std::mutex> lock(s_readback.mutex);
		++s_readback.gen; // a fence still in the queue is thrown away when it runs
		if (s_readback.sync != EGL_NO_SYNC_KHR)
			eglDestroySyncKHR(s_readback.dpy, s_readback.sync);
		s_readback.sync = EGL_NO_SYNC_KHR;
		s_readback.done = false;
	}

	bool FunctionWrapper::readbackFenceWait()
	{
		EGLDisplay dpy;
		EGLSyncKHR sync;
		{
			std::unique_lock<std::mutex> lock(s_readback.mutex);
			if (!s_readback.cv.wait_for(lock, std::chrono::milliseconds(250), [] { return s_readback.done || m_shutdown; }) ||
				!s_readback.done) {
				++s_readback.gen; // a late fence is thrown away
				return false;
			}
			s_readback.done = false;
			dpy = s_readback.dpy;
			sync = s_readback.sync;
			s_readback.sync = EGL_NO_SYNC_KHR;
		}
		if (sync == EGL_NO_SYNC_KHR)
			return true; // the GL thread ran glFinish
		const EGLint res = eglClientWaitSyncKHR(dpy, sync, 0, 250000000ull);
		eglDestroySyncKHR(dpy, sync);
		return res == EGL_CONDITION_SATISFIED_KHR;
	}
#else
	bool FunctionWrapper::readbackFenceIssue() { return false; }
	void FunctionWrapper::readbackFenceCancel() {}
	bool FunctionWrapper::readbackFenceWait() { return false; }
#endif

	void FunctionWrapper::setThreadedMode(u32 _threaded)
	{
#ifdef GL_DEBUG
		m_threaded_wrapper = true;
		m_shutdown = false;
#ifdef GL_PROFILE
		m_lastProfilingOutput = std::chrono::high_resolution_clock::now();
#endif
#else
		if (_threaded == 1) {
			m_threaded_wrapper = true;
			m_shutdown = false;
			//m_commandExecutionThread = std::thread(&FunctionWrapper::commandLoop);
		}
		else {
			m_threaded_wrapper = false;
			m_shutdown = true;
		}
#endif

	}

	void FunctionWrapper::wrBlendFunc(GLenum sfactor, GLenum dfactor)
	{
		BENCH_GL(sfactor, dfactor);
		if (m_threaded_wrapper)
			executeCommand(GlBlendFuncCommand::get(sfactor, dfactor));
		else
			ptrBlendFunc(sfactor, dfactor);
	}

	void FunctionWrapper::wrBlendFuncSeparate(GLenum sfactorcolor, GLenum dfactorcolor, GLenum sfactoralpha, GLenum dfactoralpha)
	{
		BENCH_GL(sfactorcolor, dfactorcolor, sfactoralpha, dfactoralpha);
		if (m_threaded_wrapper)
			executeCommand(GlBlendFuncSeparateCommand::get(sfactorcolor, dfactorcolor, sfactoralpha, dfactoralpha));
		else
			ptrBlendFuncSeparate(sfactorcolor, dfactorcolor, sfactoralpha, dfactoralpha);
	}


	void FunctionWrapper::wrPixelStorei(GLenum pname, GLint param)
	{
		BENCH_GL(pname, param);
		if (m_threaded_wrapper)
			executeCommand(GlPixelStoreiCommand::get(pname, param));
		else
			ptrPixelStorei(pname, param);
	}

	void FunctionWrapper::wrClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
	{
		BENCH_GL(red, green, blue, alpha);
		if (m_threaded_wrapper)
			executeCommand(GlClearColorCommand::get(red, green, blue, alpha));
		else
			ptrClearColor(red, green, blue, alpha);
	}

	void FunctionWrapper::wrCullFace(GLenum mode)
	{
		BENCH_GL(mode);
		if (m_threaded_wrapper)
			executeCommand(GlCullFaceCommand::get(mode));
		else
			ptrCullFace(mode);
	}

	void FunctionWrapper::wrDepthFunc(GLenum func)
	{
		BENCH_GL(func);
		if (m_threaded_wrapper)
			executeCommand(GlDepthFuncCommand::get(func));
		else
			ptrDepthFunc(func);
	}

	void FunctionWrapper::wrDepthMask(GLboolean flag)
	{
		BENCH_GL(flag);
		if (m_threaded_wrapper)
			executeCommand(GlDepthMaskCommand::get(flag));
		else
			ptrDepthMask(flag);
	}

	void FunctionWrapper::wrDisable(GLenum cap)
	{
		BENCH_GL(cap);
		if (m_threaded_wrapper)
			executeCommand(GlDisableCommand::get(cap));
		else
			ptrDisable(cap);
	}

	void FunctionWrapper::wrEnable(GLenum cap)
	{
		BENCH_GL(cap);
		if (m_threaded_wrapper)
			executeCommand(GlEnableCommand::get(cap));
		else
			ptrEnable(cap);
	}

	void FunctionWrapper::wrDisablei(GLenum target, GLuint index)
	{
		BENCH_GL(target, index);
		if (m_threaded_wrapper)
			executeCommand(GlDisableiCommand::get(target, index));
		else
			ptrDisablei(target, index);
	}

	void FunctionWrapper::wrEnablei(GLenum target, GLuint index)
	{
		BENCH_GL(target, index);
		if (m_threaded_wrapper)
			executeCommand(GlEnableiCommand::get(target, index));
		else
			ptrEnablei(target, index);
	}

	void FunctionWrapper::wrPolygonOffset(GLfloat factor, GLfloat units)
	{
		BENCH_GL(factor, units);
		if (m_threaded_wrapper)
			executeCommand(GlPolygonOffsetCommand::get(factor, units));
		else
			ptrPolygonOffset(factor, units);
	}

	void FunctionWrapper::wrScissor(GLint x, GLint y, GLsizei width, GLsizei height)
	{
		BENCH_GL(x, y, width, height);
		if (m_threaded_wrapper)
			executeCommand(GlScissorCommand::get(x, y, width, height));
		else
			ptrScissor(x, y, width, height);
	}

	void FunctionWrapper::wrViewport(GLint x, GLint y, GLsizei width, GLsizei height)
	{
		BENCH_GL(x, y, width, height);
		if (m_threaded_wrapper)
			executeCommand(GlViewportCommand::get(x, y, width, height));
		else
			ptrViewport(x, y, width, height);
	}

	void FunctionWrapper::wrBindTexture(GLenum target, GLuint texture)
	{
		BENCH_GL(target, bench::texture(texture));
		if (m_threaded_wrapper)
			executeCommand(GlBindTextureCommand::get(target, texture));
		else
			ptrBindTexture(target, texture);
	}

	void FunctionWrapper::wrTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels)
	{
		BENCH_GL(target, level, internalformat, width, height, border, format, type);
		if (m_threaded_wrapper) {
			int totalBytes = getTextureBytes(format, type, width, height);

			PoolBufferPointer data;
			if (totalBytes > 0 && pixels != nullptr) {
				data = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(pixels), totalBytes);
			}

			if (totalBytes < 0) {
				LOG(LOG_ERROR, "INVALID TEXTURE: format=%d type=%d total=%d", format, type, totalBytes);
			}

			BENCH_DATA(upload(data));
			executeCommand(GlTexImage2DCommand::get(target, level, internalformat, width, height, border,
				format, type, data));
		}
		else
			ptrTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
	}

	void FunctionWrapper::wrTexParameteri(GLenum target, GLenum pname, GLint param)
	{
		BENCH_GL(target, pname, param);
		if (m_threaded_wrapper)
			executeCommand(GlTexParameteriCommand::get(target, pname, param));
		else
			ptrTexParameteri(target, pname, param);
	}

	void FunctionWrapper::wrGetIntegerv(GLenum pname, GLint* data)
	{
		BENCH_GL(pname);
		if (m_threaded_wrapper)
			executeCommand(GlGetIntegervCommand::get(pname, data));
		else
			ptrGetIntegerv(pname, data);
	}

	const GLubyte* FunctionWrapper::wrGetString(GLenum name)
	{
		BENCH_GL(name);
		const GLubyte* returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlGetStringCommand::get(name, returnValue));
		else
			returnValue = ptrGetString(name);

		return returnValue;
	}

	void FunctionWrapper::wrReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels)
	{
		BENCH_GL(x, y, width, height, format, type, pixels != nullptr);
		if (m_threaded_wrapper)
			if (pixels == nullptr) {
				GlReadPixelsAsyncCommand::setBoundBuffer(GlBindBufferCommand::getBoundBuffer(GL_PIXEL_PACK_BUFFER));
				executeCommand(GlReadPixelsAsyncCommand::get(x, y, width, height, format, type));
			} else {
				executeCommand(GlReadPixelsCommand::get(x, y, width, height, format, type, pixels));
			}
		else
			ptrReadPixels(x, y, width, height, format, type, pixels);
	}

	void  FunctionWrapper::wrTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels)
	{
		BENCH_GL(target, level, xoffset, yoffset, width, height, format, type);
		if (m_threaded_wrapper) {
			int totalBytes = getTextureBytes(format, type, width, height);

			PoolBufferPointer data;
			if (totalBytes > 0 && pixels != nullptr) {
				data = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(pixels), totalBytes);
			}

			if (totalBytes < 0) {
				LOG(LOG_ERROR, "INVALID TEXTURE: format=%d type=%d total=%d", format, type, totalBytes);
			}

			BENCH_DATA(upload(data));
			executeCommand(GlTexSubImage2DUnbufferedCommand::get(target, level, xoffset, yoffset, width, height, format, type, data));
		} else
			ptrTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels);
	}

	void FunctionWrapper::wrDrawArrays(GLenum mode, GLint first, GLsizei count)
	{
		BENCH_GL(mode, first, count);
		if (m_threaded_wrapper) {
			if (m_fastVertexAttributes) {
				executeCommand(GlDrawArraysCommand::get(mode, first, count));
			} else {
				const char* ptr = GlVertexAttribPointerManager::getSmallestPtr();
				PoolBufferPointer buffer = OpenGlCommand::m_ringBufferPool.createPoolBuffer(ptr, (count + 1)*GlVertexAttribPointerManager::getStride());
				BENCH_DATA(vertices(buffer, count, first));
				executeCommand(GlDrawArraysUnbufferedCommand::get(mode, first, count, buffer));
			}
		} else {
			ptrDrawArrays(mode, first, count);
		}
	}

	GLenum FunctionWrapper::wrGetError()
	{
#ifdef GL_DEBUG
		BENCH_GL();
		GLenum returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlGetErrorCommand::get(returnValue));
		else
			returnValue = ptrGetError();

		return returnValue;
#else
		return GL_NO_ERROR;
#endif
	}

	void FunctionWrapper::wrDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
	{
		BENCH_GL(mode, count, type);
		if (!m_threaded_wrapper) {
			ptrDrawElements(mode, count, type, indices);
			return;
		}

		int typeSizeBytes;
		unsigned int maxElementIndex;

		switch (type) {
		case GL_UNSIGNED_BYTE:
			typeSizeBytes = 1;
			maxElementIndex = 0;
			for (int index = 0; index < count; ++index) {
				unsigned int value = reinterpret_cast<const uint8_t*>(indices)[index];
				if (maxElementIndex < value) maxElementIndex = value;
			}
			break;
		case GL_UNSIGNED_SHORT:
			typeSizeBytes = 2;
			maxElementIndex = 0;
			for (int index = 0; index < count; ++index) {
				unsigned int value = reinterpret_cast<const uint16_t*>(indices)[index];
				if (maxElementIndex < value) maxElementIndex = value;
			}
			break;
		case GL_UNSIGNED_INT:
			typeSizeBytes = 4;
			maxElementIndex = 0;
			for (int index = 0; index < count; ++index) {
				unsigned int value = reinterpret_cast<const uint32_t*>(indices)[index];
				if (maxElementIndex < value) maxElementIndex = value;
			}
			break;
		default:
			typeSizeBytes = 1;
			maxElementIndex = 0;
			for (int index = 0; index < count; ++index) {
				unsigned int value = reinterpret_cast<const uint8_t*>(indices)[index];
				if (maxElementIndex < value) maxElementIndex = value;
			}
		}

		const char* ptr = GlVertexAttribPointerManager::getSmallestPtr();
		PoolBufferPointer buffer = OpenGlCommand::m_ringBufferPool.createPoolBuffer(ptr, (maxElementIndex + 1)*GlVertexAttribPointerManager::getStride());
		PoolBufferPointer elementsCopy = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(indices), count*typeSizeBytes);

		BENCH_DATA(upload(elementsCopy));
		BENCH_DATA(vertices(buffer, count, 0, indices, typeSizeBytes));
		executeCommand(GlDrawElementsUnbufferedCommand::get(mode, count, type, elementsCopy, buffer));
	}

	void FunctionWrapper::wrLineWidth(GLfloat width)
	{
		BENCH_GL(width);
		if (m_threaded_wrapper)
			executeCommand(GlLineWidthCommand::get(width));
		else
			ptrLineWidth(width);
	}

	void FunctionWrapper::wrClear(GLbitfield mask)
	{
		BENCH_GL(mask);
		if (m_threaded_wrapper)
			executeCommand(GlClearCommand::get(mask));
		else
			ptrClear(mask);
	}

	void FunctionWrapper::wrClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat *value)
	{
		BENCH_GL(buffer, drawbuffer);
		if (!m_threaded_wrapper) {
			ptrClearBufferfv(buffer, drawbuffer, value);
			return;
		}

		int numValues = 0;

		switch (buffer) {
		case GL_COLOR:
			numValues = 4;
			break;
		case GL_DEPTH:
		case GL_STENCIL:
			numValues = 1;
			break;
		default:
			numValues = 1;
		}

		PoolBufferPointer values = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(value), numValues*sizeof(GLfloat));
		BENCH_DATA(upload(values));
		executeCommand(GlClearBufferfvCommand::get(buffer, drawbuffer, values));
	}

	void FunctionWrapper::wrGetFloatv(GLenum pname, GLfloat* data)
	{
		BENCH_GL(pname);
		if (m_threaded_wrapper)
			executePriorityCommand(GlGetFloatvCommand::get(pname, data));
		else
			ptrGetFloatv(pname, data);
	}

	void FunctionWrapper::wrDeleteTextures(GLsizei n, const GLuint *textures)
	{
		BENCH_GL(n);
		BENCH_DATA(texture.deleted(n, textures));
		if (m_threaded_wrapper) {
			PoolBufferPointer texture = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(textures), n*sizeof(GLuint));
			executeCommand(GlDeleteTexturesCommand::get(n, texture));
		}
		else
			ptrDeleteTextures(n, textures);
	}

	void FunctionWrapper::wrGenTextures(GLsizei n, GLuint* textures)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper) {
			GLsizei got = 0;
			while (got < n && s_texNamePool.try_dequeue(textures[got]))
				++got;
			if (s_texNamePool.size_approx() < TEX_NAME_LOW &&
				!s_texNameRefillQueued.exchange(true, std::memory_order_acq_rel))
				executeCommand(GlTexNamePoolRefillCommand::get());
			if (got < n)
				executePriorityCommand(GlGenTexturesCommand::get(n - got, textures + got));
		}
		else
			ptrGenTextures(n, textures);
		BENCH_DATA(texture.generated(n, textures));
	}

	void FunctionWrapper::wrTexParameterf(GLenum target, GLenum pname, GLfloat param)
	{
		BENCH_GL(target, pname, param);
		if (m_threaded_wrapper)
			executeCommand(GlTexParameterfCommand::get(target, pname, param));
		else
			ptrTexParameterf(target, pname, param);
	}

	void FunctionWrapper::wrActiveTexture(GLenum texture)
	{
		BENCH_GL(texture);
		if (m_threaded_wrapper)
			executeCommand(GlActiveTextureCommand::get(texture));
		else
			ptrActiveTexture(texture);
	}

	void FunctionWrapper::wrBlendColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
	{
		BENCH_GL(red, green, blue, alpha);
		if (m_threaded_wrapper)
			executeCommand(GlBlendColorCommand::get(red, green, blue, alpha));
		else
			ptrBlendColor(red, green, blue, alpha);
	}

	void FunctionWrapper::wrReadBuffer(GLenum src)
	{
		BENCH_GL(src);
		if (m_threaded_wrapper)
			executeCommand(GlReadBufferCommand::get(src));
		else
			ptrReadBuffer(src);
	}

	GLuint FunctionWrapper::wrCreateShader(GLenum type)
	{
		BENCH_GL(type);
		GLuint returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlCreateShaderCommand::get(type, returnValue));
		else
			returnValue = ptrCreateShader(type);

		BENCH_DATA(shaderName.generated(1, &returnValue));
		return returnValue;
	}

	void FunctionWrapper::wrCompileShader(GLuint shader)
	{
		BENCH_GL(bench::shaderName(shader));
		if (m_threaded_wrapper)
			executeCommand(GlCompileShaderCommand::get(shader));
		else
			ptrCompileShader(shader);
	}

	void FunctionWrapper::wrShaderSource(GLuint shader, GLsizei count, const GLchar *const*string, const GLint *length)
	{
		BENCH_GL(bench::shaderName(shader), count);
		if (m_threaded_wrapper) {
			std::vector<std::string> stringData(count);

			if (length == nullptr) {
				for (unsigned int index = 0; index < stringData.size(); ++index) {
					stringData[index] = string[index];
				}
			} else {
				for (unsigned int index = 0; index < stringData.size(); ++index) {
					std::string tempString;
					tempString.assign(string[index], length[index]);
					stringData[index] = tempString;
				}
			}

			BENCH_DATA(sources(stringData));
			executeCommand(GlShaderSourceCommand::get(shader, stringData));
		} else
			ptrShaderSource(shader, count, string, length);
	}

	GLuint FunctionWrapper::wrCreateProgram()
	{
		BENCH_GL();
		GLuint returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlCreateProgramCommand::get(returnValue));
		else
			returnValue = ptrCreateProgram();

		BENCH_DATA(programName.generated(1, &returnValue));
		return returnValue;
	}

	void FunctionWrapper::wrAttachShader(GLuint program, GLuint shader)
	{
		BENCH_GL(bench::programName(program), bench::shaderName(shader));
		if (m_threaded_wrapper)
			executeCommand(GlAttachShaderCommand::get(program, shader));
		else
			ptrAttachShader(program, shader);
	}

	void FunctionWrapper::wrLinkProgram(GLuint program)
	{
		BENCH_GL(bench::programName(program));
		if (m_threaded_wrapper)
			executeCommand(GlLinkProgramCommand::get(program));
		else
			ptrLinkProgram(program);
	}

	void FunctionWrapper::wrUseProgram(GLuint program)
	{
		BENCH_GL(bench::programName(program));
		if (m_threaded_wrapper)
			executeCommand(GlUseProgramCommand::get(program));
		else
			ptrUseProgram(program);
	}

	GLint FunctionWrapper::wrGetUniformLocation(GLuint program, const GLchar *name)
	{
		BENCH_GL(bench::programName(program));
		BENCH_DATA(string(name));
		GLint returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlGetUniformLocationCommand::get(program, name, returnValue));
		else
			returnValue = ptrGetUniformLocation(program, name);

		return returnValue;
	}

	void FunctionWrapper::wrUniform1i(GLint location, GLint v0)
	{
		BENCH_GL(location, v0);
		if (m_threaded_wrapper)
			executeCommand(GlUniform1iCommand::get(location, v0));
		else
			ptrUniform1i(location, v0);
	}

	void FunctionWrapper::wrUniform1f(GLint location, GLfloat v0)
	{
		BENCH_GL(location, v0);
		if (m_threaded_wrapper)
			executeCommand(GlUniform1fCommand::get(location, v0));
		else
			ptrUniform1f(location, v0);
	}

	void FunctionWrapper::wrUniform2f(GLint location, GLfloat v0, GLfloat v1)
	{
		BENCH_GL(location, v0, v1);
		if (m_threaded_wrapper)
			executeCommand(GlUniform2fCommand::get(location, v0, v1));
		else
			ptrUniform2f(location, v0, v1);
	}

	void FunctionWrapper::wrUniform2i(GLint location, GLint v0, GLint v1)
	{
		BENCH_GL(location, v0, v1);
		if (m_threaded_wrapper)
			executeCommand(GlUniform2iCommand::get(location, v0, v1));
		else
			ptrUniform2i(location, v0, v1);
	}

	void FunctionWrapper::wrUniform4i(GLint location, GLint v0, GLint v1, GLint v2, GLint v3)
	{
		BENCH_GL(location, v0, v1, v2, v3);
		if (m_threaded_wrapper)
			executeCommand(GlUniform4iCommand::get(location, v0, v1, v2, v3));
		else
			ptrUniform4i(location, v0, v1, v2, v3);
	}


	void FunctionWrapper::wrUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
	{
		BENCH_GL(location, v0, v1, v2, v3);
		if (m_threaded_wrapper)
			executeCommand(GlUniform4fCommand::get(location, v0, v1, v2, v3));
		else
			ptrUniform4f(location, v0, v1, v2, v3);
	}

	void FunctionWrapper::wrUniform3fv(GLint location, GLsizei count, const GLfloat *value)
	{
		BENCH_GL(location, count);
		if (m_threaded_wrapper) {
			PoolBufferPointer values = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(value), 3 * sizeof(GLfloat) * count);
			BENCH_DATA(upload(values));
			executeCommand(GlUniform3fvCommand::get(location, count, values));
		} else
			ptrUniform3fv(location, count, value);
	}

	void FunctionWrapper::wrUniform4fv(GLint location, GLsizei count, const GLfloat *value)
	{
		BENCH_GL(location, count);
		if (m_threaded_wrapper) {
			PoolBufferPointer values = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(value), 4 * sizeof(GLfloat) * count);
			BENCH_DATA(upload(values));
			executeCommand(GlUniform4fvCommand::get(location, count, values));
		} else
			ptrUniform4fv(location, count, value);
	}

	void FunctionWrapper::wrDetachShader(GLuint program, GLuint shader)
	{
		BENCH_GL(bench::programName(program), bench::shaderName(shader));
		if (m_threaded_wrapper)
			executeCommand(GlDetachShaderCommand::get(program, shader));
		else
			ptrDetachShader(program, shader);
	}

	void FunctionWrapper::wrDeleteShader(GLuint shader)
	{
		BENCH_GL(bench::shaderName(shader));
		if (m_threaded_wrapper)
			executeCommand(GlDeleteShaderCommand::get(shader));
		else
			ptrDeleteShader(shader);
	}

	void FunctionWrapper::wrDeleteProgram(GLuint program)
	{
		BENCH_GL(bench::programName(program));
		if (m_threaded_wrapper)
			executeCommand(GlDeleteProgramCommand::get(program));
		else
			ptrDeleteProgram(program);
	}

	void FunctionWrapper::wrGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar *infoLog)
	{
		BENCH_GL(bench::programName(program), bufSize);
		if (m_threaded_wrapper)
			executeCommand(GlGetProgramInfoLogCommand::get(program, bufSize, length, infoLog));
		else
			ptrGetProgramInfoLog(program, bufSize, length, infoLog);
	}

	void FunctionWrapper::wrGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar *infoLog)
	{
		BENCH_GL(bench::shaderName(shader), bufSize);
		if (m_threaded_wrapper)
			executeCommand(GlGetShaderInfoLogCommand::get(shader, bufSize, length, infoLog));
		else
			ptrGetShaderInfoLog(shader, bufSize, length, infoLog);
	}

	void FunctionWrapper::wrGetShaderiv(GLuint shader, GLenum pname, GLint* params)
	{
		BENCH_GL(bench::shaderName(shader), pname);
		if (m_threaded_wrapper)
			executeCommand(GlGetShaderivCommand::get(shader, pname, params));
		else
			ptrGetShaderiv(shader, pname, params);
	}

	void FunctionWrapper::wrGetProgramiv(GLuint program, GLenum pname, GLint* params)
	{
		BENCH_GL(bench::programName(program), pname);
		if (m_threaded_wrapper)
			executeCommand(GlGetProgramivCommand::get(program, pname, params));
		else
			ptrGetProgramiv(program, pname, params);
	}

	void FunctionWrapper::wrEnableVertexAttribArray(GLuint index)
	{
		BENCH_GL(index);
		if (m_threaded_wrapper) {
			GlVertexAttribPointerManager::enableVertexAttributeIndex(index);
			executeCommand(GlEnableVertexAttribArrayCommand::get(index));
		}
		else
			ptrEnableVertexAttribArray(index);
	}

	void FunctionWrapper::wrDisableVertexAttribArray(GLuint index)
	{
		BENCH_GL(index);
		if (m_threaded_wrapper) {
			GlVertexAttribPointerManager::disableVertexAttributeIndex(index);
			executeCommand(GlDisableVertexAttribArrayCommand::get(index));
		} else
			ptrDisableVertexAttribArray(index);
	}

	void FunctionWrapper::wrVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer)
	{
		BENCH_GL(index, size, type, normalized, stride, m_fastVertexAttributes ? uintptr_t(pointer) : 0);
		if (m_threaded_wrapper) {
			if (m_fastVertexAttributes) {
				executeCommand(GlVertexAttribPointerBufferedCommand::get(index, size, type, normalized, stride, pointer));
			} else {
				GlVertexAttribPointerManager::update(index, size, type, normalized, stride, pointer);
				executeCommand(GlVertexAttribPointerUnbufferedCommand::get(index, size, type, normalized, stride, pointer));
			}
		}
		else
			ptrVertexAttribPointer(index, size, type, normalized, stride, pointer);
	}

	void FunctionWrapper::wrBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
	{
		BENCH_GL(bench::programName(program), index);
		BENCH_DATA(string(name));
		if (m_threaded_wrapper)
			executeCommand(GlBindAttribLocationCommand::get(program, index, name));
		else
			ptrBindAttribLocation(program, index, name);
	}

	void FunctionWrapper::wrVertexAttrib1f(GLuint index, GLfloat x)
	{
		BENCH_GL(index, x);
		if (m_threaded_wrapper)
			executeCommand(GlVertexAttrib1fCommand::get(index, x));
		else
			ptrVertexAttrib1f(index, x);
	}

	void FunctionWrapper::wrVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
	{
		BENCH_GL(index, x, y, z, w);
		if (m_threaded_wrapper)
			executeCommand(GlVertexAttrib4fCommand::get(index, x, y, z, w));
		else
			ptrVertexAttrib4f(index, x, y, z, w);
	}

	void FunctionWrapper::wrVertexAttrib4fv(GLuint index, const GLfloat *v)
	{
		BENCH_GL(index);
		if (m_threaded_wrapper) {
			PoolBufferPointer values = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(v), 4 * sizeof(GLfloat));
			BENCH_DATA(upload(values));
			executeCommand(GlVertexAttrib4fvCommand::get(index, values));
		} else
			ptrVertexAttrib4fv(index, v);
	}

	void FunctionWrapper::wrDepthRangef(GLfloat n, GLfloat f)
	{
		BENCH_GL(n, f);
		if (m_threaded_wrapper)
			executeCommand(GlDepthRangefCommand::get(n, f));
		else
			ptrDepthRangef(n, f);
	}

	void FunctionWrapper::wrClearDepthf(GLfloat d)
	{
		BENCH_GL(d);
		if (m_threaded_wrapper)
			executeCommand(GlClearDepthfCommand::get(d));
		else
			ptrClearDepthf(d);
	}

	void FunctionWrapper::wrDrawBuffers(GLsizei n, const GLenum *bufs)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper) {
			PoolBufferPointer bufsPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(bufs), n*sizeof(GLenum));
			BENCH_DATA(upload(bufsPtr));
			executeCommand(GlDrawBuffersCommand::get(n, bufsPtr));
		} else
			ptrDrawBuffers(n, bufs);
	}

	void FunctionWrapper::wrGenFramebuffers(GLsizei n, GLuint* framebuffers)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlGenFramebuffersCommand::get(n, framebuffers));
		else
			ptrGenFramebuffers(n, framebuffers);
		BENCH_DATA(framebufferName.generated(n, framebuffers));
	}

	void FunctionWrapper::wrBindFramebuffer(GLenum target, GLuint framebuffer)
	{
		BENCH_GL(target, bench::framebufferName(framebuffer));
		if (m_threaded_wrapper)
			executeCommand(GlBindFramebufferCommand::get(target, framebuffer));
		else
			ptrBindFramebuffer(target, framebuffer);
	}

	void FunctionWrapper::wrDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
	{
		BENCH_GL(n);
		BENCH_DATA(framebufferName.deleted(n, framebuffers));
		if (m_threaded_wrapper) {
			PoolBufferPointer framebuffersPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(framebuffers), n*sizeof(GLuint));
			executeCommand(GlDeleteFramebuffersCommand::get(n, framebuffersPtr));
		} else
			ptrDeleteFramebuffers(n, framebuffers);
	}

	void FunctionWrapper::wrFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
	{
		BENCH_GL(target, attachment, textarget, bench::texture(texture), level);
		if (m_threaded_wrapper)
			executeCommand(GlFramebufferTexture2DCommand::get(target, attachment, textarget, texture, level));
		else
			ptrFramebufferTexture2D(target, attachment, textarget, texture, level);
	}

	void FunctionWrapper::wrTexImage2DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations)
	{
		BENCH_GL(target, samples, internalformat, width, height, fixedsamplelocations);
		if (m_threaded_wrapper)
			executeCommand(GlTexImage2DMultisampleCommand::get(target, samples, internalformat, width, height, fixedsamplelocations));
		else
			ptrTexImage2DMultisample(target, samples, internalformat, width, height, fixedsamplelocations);
	}

	void FunctionWrapper::wrTexStorage2DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations)
	{
		BENCH_GL(target, samples, internalformat, width, height, fixedsamplelocations);
		if (m_threaded_wrapper)
			executeCommand(GlTexStorage2DMultisampleCommand::get(target, samples, internalformat, width, height, fixedsamplelocations));
		else
			ptrTexStorage2DMultisample(target, samples, internalformat, width, height, fixedsamplelocations);
	}

	void FunctionWrapper::wrGenRenderbuffers(GLsizei n, GLuint* renderbuffers)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlGenRenderbuffersCommand::get(n, renderbuffers));
		else
			ptrGenRenderbuffers(n, renderbuffers);
		BENCH_DATA(renderbufferName.generated(n, renderbuffers));
	}

	void FunctionWrapper::wrBindRenderbuffer(GLenum target, GLuint renderbuffer)
	{
		BENCH_GL(target, bench::renderbufferName(renderbuffer));
		if (m_threaded_wrapper)
			executeCommand(GlBindRenderbufferCommand::get(target, renderbuffer));
		else
			ptrBindRenderbuffer(target, renderbuffer);
	}

	void FunctionWrapper::wrRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
	{
		BENCH_GL(target, internalformat, width, height);
		if (m_threaded_wrapper)
			executeCommand(GlRenderbufferStorageCommand::get(target, internalformat, width, height));
		else
			ptrRenderbufferStorage(target, internalformat, width, height);
	}

	void FunctionWrapper::wrDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers)
	{
		BENCH_GL(n);
		BENCH_DATA(renderbufferName.deleted(n, renderbuffers));
		if (m_threaded_wrapper) {
			PoolBufferPointer renderbuffersPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(renderbuffers), n*sizeof(GLuint));
			executeCommand(GlDeleteRenderbuffersCommand::get(n, renderbuffersPtr));
		} else
			ptrDeleteRenderbuffers(n, renderbuffers);
	}

	void FunctionWrapper::wrFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer)
	{
		BENCH_GL(target, attachment, renderbuffertarget, bench::renderbufferName(renderbuffer));
		if (m_threaded_wrapper)
			executeCommand(GlFramebufferRenderbufferCommand::get(target, attachment, renderbuffertarget, renderbuffer));
		else
			ptrFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer);
	}

	GLenum FunctionWrapper::wrCheckFramebufferStatus(GLenum target)
	{
#ifdef GL_DEBUG
		BENCH_GL(target);
		GLenum returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlCheckFramebufferStatusCommand::get(target, returnValue));
		else
			returnValue = ptrCheckFramebufferStatus(target);

		return returnValue;
#else
		return GL_FRAMEBUFFER_COMPLETE;
#endif
	}

	void FunctionWrapper::wrBlitFramebuffer(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter)
	{
		BENCH_GL(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
		if (m_threaded_wrapper)
			executeCommand(GlBlitFramebufferCommand::get(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter));
		else
			ptrBlitFramebuffer(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
	}

	void FunctionWrapper::wrGenVertexArrays(GLsizei n, GLuint* arrays)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlGenVertexArraysCommand::get(n, arrays));
		else
			ptrGenVertexArrays(n, arrays);
		BENCH_DATA(vertexArrayName.generated(n, arrays));
	}

	void FunctionWrapper::wrBindVertexArray(GLuint array)
	{
		BENCH_GL(bench::vertexArrayName(array));
		if (m_threaded_wrapper)
			executeCommand(GlBindVertexArrayCommand::get(array));
		else
			ptrBindVertexArray(array);
	}

	void FunctionWrapper::wrDeleteVertexArrays(GLsizei n, const GLuint *arrays)
	{
		BENCH_GL(n);
		BENCH_DATA(vertexArrayName.deleted(n, arrays));
		if (m_threaded_wrapper) {
			PoolBufferPointer arraysPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(arrays), n*sizeof(GLuint));
			executeCommand(GlDeleteVertexArraysCommand::get(n, arraysPtr));
		} else
			ptrDeleteVertexArrays(n, arrays);
	}

	void FunctionWrapper::wrGenBuffers(GLsizei n, GLuint* buffers)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlGenBuffersCommand::get(n, buffers));
		else
			ptrGenBuffers(n, buffers);
		BENCH_DATA(bufferName.generated(n, buffers));
	}

	void FunctionWrapper::wrBindBuffer(GLenum target, GLuint buffer)
	{
		BENCH_GL(target, bench::bufferName(buffer));
		if (m_threaded_wrapper) {
			GlBindBufferCommand::setBoundBuffer(target, buffer);
			executeCommand(GlBindBufferCommand::get(target, buffer));
		}
		else
			ptrBindBuffer(target, buffer);
	}

	void  FunctionWrapper::wrBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
	{
		BENCH_GL(target, size, usage);
		if (m_threaded_wrapper) {
			if (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER)
				m_fastVertexAttributes = true;

			PoolBufferPointer dataPtr;
			if (data != nullptr) {
				dataPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(data), size);
			}
			BENCH_DATA(upload(dataPtr));
			executeCommand(GlBufferDataCommand::get(target, size, dataPtr, usage));
		}
		else
			ptrBufferData(target, size, data, usage);
	}

	void FunctionWrapper::wrMapBuffer(GLenum target, GLenum access)
	{
		BENCH_GL(target, access);
		if (m_threaded_wrapper)
			executeCommand(GlMapBufferCommand::get(target, access));
		else
			ptrMapBuffer(target, access);
	}

	void* FunctionWrapper::wrMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
	{
		BENCH_GL(target, offset, length, access);
		void* returnValue;

		if (m_threaded_wrapper) {
			GLuint boundPixelBuffer = GlReadPixelsAsyncCommand::getBoundBuffer();
			if (target == GL_PIXEL_PACK_BUFFER && access == GL_MAP_READ_BIT &&
				GlBindBufferCommand::getBoundBuffer(GL_PIXEL_PACK_BUFFER) != boundPixelBuffer) {
				executeCommand(GlMapBufferRangeReadAsyncCommand::get(target, offset, length, access));
				GLuint buffer = GlBindBufferCommand::getBoundBuffer(target);
				returnValue = GlMapBufferRangeReadAsyncCommand::getData(buffer, length)->data();
			}
			else if (access == GlMapBufferRangeWriteAsyncCommand::WRITE_ACCESS_ASYNC) {
				GlMapBufferRangeWriteAsyncCommand::setTemp(target, offset, length, access);
				returnValue = GlMapBufferRangeWriteAsyncCommand::getData(target, length)->data();
			}
			else {
				executeCommand(GlMapBufferRangeCommand::get(target, offset, length, access, returnValue));
			}
		}
		else {
			returnValue = ptrMapBufferRange(target, offset, length, access);
		}

		return returnValue;
	}

	GLboolean FunctionWrapper::wrUnmapBuffer(GLenum target)
	{
		BENCH_GL(target);
		GLboolean returnValue = GL_TRUE;

		if (m_threaded_wrapper) {

			GLbitfield accessTemp = GlMapBufferRangeWriteAsyncCommand::getTempAccess();
			GLenum targetTemp = GlMapBufferRangeWriteAsyncCommand::getTempTarget();

			if (accessTemp == GlMapBufferRangeWriteAsyncCommand::WRITE_ACCESS_ASYNC &&
				target == targetTemp) {
				GLintptr offsetTemp = GlMapBufferRangeWriteAsyncCommand::getTempOffset();
				GLsizeiptr lengthTemp = GlMapBufferRangeWriteAsyncCommand::getTempLength();
				auto dataToCopy = GlMapBufferRangeWriteAsyncCommand::getData(targetTemp, lengthTemp);

				PoolBufferPointer buffer = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<char*>(dataToCopy->data()), dataToCopy->size());
				BENCH_DATA(bytes(dataToCopy->data(), lengthTemp));
				executeCommand(GlMapBufferRangeWriteAsyncCommand::get(targetTemp, offsetTemp, lengthTemp, accessTemp, buffer));
				GlMapBufferRangeWriteAsyncCommand::setTemp(0, 0, 0, 0);
			}

			executeCommand(GlUnmapBufferAsyncCommand::get(target));
		} else
			returnValue = ptrUnmapBuffer(target);

		return returnValue;
	}

	void FunctionWrapper::wrDeleteBuffers(GLsizei n, const GLuint *buffers)
	{
		BENCH_GL(n);
		BENCH_DATA(bufferName.deleted(n, buffers));
		if (m_threaded_wrapper) {
			PoolBufferPointer buffersPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(buffers), n*sizeof(GLuint));
			executeCommand(GlDeleteBuffersCommand::get(n, buffersPtr));
		}
		else
			ptrDeleteBuffers(n, buffers);
	}

	void FunctionWrapper::wrBindImageTexture(GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format)
	{
		BENCH_GL(unit, bench::texture(texture), level, layered, layer, access, format);
		if (m_threaded_wrapper)
			executeCommand(GlBindImageTextureCommand::get(unit, texture, level, layered, layer, access, format));
		else
			ptrBindImageTexture(unit, texture, level, layered, layer, access, format);
	}

	void FunctionWrapper::wrMemoryBarrier(GLbitfield barriers)
	{
		BENCH_GL(barriers);
		if (m_threaded_wrapper)
			executeCommand(GlMemoryBarrierCommand::get(barriers));
		else
			ptrMemoryBarrier(barriers);
	}

	void FunctionWrapper::wrTextureBarrier()
	{
		BENCH_GL();
		if (m_threaded_wrapper)
			executeCommand(GlTextureBarrierCommand::get());
		else
			ptrTextureBarrier();
	}

	void FunctionWrapper::wrTextureBarrierNV()
	{
		BENCH_GL();
		if (m_threaded_wrapper)
			executeCommand(GlTextureBarrierNVCommand::get());
		else
			ptrTextureBarrierNV();
	}

	const GLubyte* FunctionWrapper::wrGetStringi(GLenum name, GLuint index)
	{
		BENCH_GL(name, index);
		const GLubyte* returnValue;

		if (m_threaded_wrapper)
			executePriorityCommand(GlGetStringiCommand::get(name, index, returnValue));
		else
			returnValue = ptrGetStringi(name, index);

		return returnValue;
	}

	void FunctionWrapper::wrInvalidateFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments)
	{
		BENCH_GL(target, numAttachments);
		if (m_threaded_wrapper) {
			PoolBufferPointer attachmentsPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(attachments), numAttachments*sizeof(GLenum));
			BENCH_DATA(upload(attachmentsPtr));
			executeCommand(GlInvalidateFramebufferCommand::get(target, numAttachments, attachmentsPtr));
		} else
			ptrInvalidateFramebuffer(target, numAttachments, attachments);
	}

	void  FunctionWrapper::wrBufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags)
	{
		BENCH_GL(target, size, flags);
		if (m_threaded_wrapper) {
			if (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER)
				m_fastVertexAttributes = true;

			PoolBufferPointer dataPtr;
			if (data != nullptr) {
				dataPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(data), size);
			}

			BENCH_DATA(upload(dataPtr));
			executeCommand(GlBufferStorageCommand::get(target, size, dataPtr, flags));
		} else
			ptrBufferStorage(target, size, data, flags);
	}

	GLsync FunctionWrapper::wrFenceSync(GLenum condition, GLbitfield flags)
	{
		BENCH_GL(condition, flags);
		GLsync returnValue;

		if (m_threaded_wrapper)
			executePriorityCommand(GlFenceSyncCommand::get(condition, flags, returnValue));
		else
			returnValue = ptrFenceSync(condition, flags);

		BENCH_DATA(handle(returnValue));
		return returnValue;
	}

	void FunctionWrapper::wrClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout)
	{
		BENCH_GL(bench::handle(sync), flags, timeout);
		if (m_threaded_wrapper)
			executePriorityCommand(GlClientWaitSyncCommand::get(sync, flags, timeout));
		else
			ptrClientWaitSync(sync, flags, timeout);
	}

	void FunctionWrapper::wrDeleteSync(GLsync sync)
	{
		BENCH_GL(bench::handle(sync));
		BENCH_DATA(handles.erase(sync));
		if (m_threaded_wrapper)
			executeCommand(GlDeleteSyncCommand::get(sync));
		else
			ptrDeleteSync(sync);
	}

	GLuint FunctionWrapper::wrGetUniformBlockIndex(GLuint program, GLchar *uniformBlockName)
	{
		BENCH_GL(bench::programName(program));
		BENCH_DATA(string(uniformBlockName));
		GLuint returnValue;

		if (m_threaded_wrapper)
			executeCommand(GlGetUniformBlockIndexCommand::get(program, uniformBlockName, returnValue));
		else
			returnValue = ptrGetUniformBlockIndex(program, uniformBlockName);

		return returnValue;
	}

	void FunctionWrapper::wrUniformBlockBinding(GLuint program, GLuint uniformBlockIndex, GLuint uniformBlockBinding)
	{
		BENCH_GL(bench::programName(program), uniformBlockIndex, uniformBlockBinding);
		if (m_threaded_wrapper)
			executeCommand(GlUniformBlockBindingCommand::get(program, uniformBlockIndex, uniformBlockBinding));
		else
			ptrUniformBlockBinding(program, uniformBlockIndex, uniformBlockBinding);
	}

	void FunctionWrapper::wrGetActiveUniformBlockiv(GLuint program, GLuint uniformBlockIndex, GLenum pname, GLint* params)
	{
		BENCH_GL(bench::programName(program), uniformBlockIndex, pname);
		if (m_threaded_wrapper)
			executeCommand(GlGetActiveUniformBlockivCommand::get(program, uniformBlockIndex, pname, params));
		else
			ptrGetActiveUniformBlockiv(program, uniformBlockIndex, pname, params);
	}

	void FunctionWrapper::wrGetUniformIndices(GLuint program, GLsizei uniformCount, const GLchar *const*uniformNames, GLuint* uniformIndices)
	{
		BENCH_GL(bench::programName(program), uniformCount);
		BENCH_DATA(strings(uniformCount, uniformNames));
		if (m_threaded_wrapper)
			executeCommand(GlGetUniformIndicesCommand::get(program, uniformCount, uniformNames, uniformIndices));
		else
			ptrGetUniformIndices(program, uniformCount, uniformNames, uniformIndices);
	}

	void FunctionWrapper::wrGetActiveUniformsiv(GLuint program, GLsizei uniformCount, const GLuint *uniformIndices, GLenum pname, GLint* params)
	{
		BENCH_GL(bench::programName(program), uniformCount, pname);
		BENCH_DATA(bytes(uniformIndices, uniformCount * sizeof(*uniformIndices)));
		if (m_threaded_wrapper)
			executeCommand(GlGetActiveUniformsivCommand::get(program, uniformCount, uniformIndices, pname, params));
		else
			ptrGetActiveUniformsiv(program, uniformCount, uniformIndices, pname, params);
	}

	void FunctionWrapper::wrBindBufferBase(GLenum target, GLuint index, GLuint buffer)
	{
		BENCH_GL(target, index, bench::bufferName(buffer));
		if (m_threaded_wrapper)
			executeCommand(GlBindBufferBaseCommand::get(target, index, buffer));
		else
			ptrBindBufferBase(target, index, buffer);
	}

	void  FunctionWrapper::wrBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
	{
		BENCH_GL(target, offset, size);
		if (m_threaded_wrapper) {
			PoolBufferPointer dataPtr;
			if (data != nullptr) {
				dataPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(data), size);
			}

			BENCH_DATA(upload(dataPtr));
			executeCommand(GlBufferSubDataCommand::get(target, offset, size, dataPtr));
		} else
			ptrBufferSubData(target, offset, size, data);
	}

	void FunctionWrapper::wrGetProgramBinary(GLuint program, GLsizei bufSize, GLsizei* length, GLenum* binaryFormat, void *binary)
	{
		BENCH_GL(bench::programName(program), bufSize);
		if (m_threaded_wrapper)
			executeCommand(GlGetProgramBinaryCommand::get(program, bufSize, length, binaryFormat, binary));
		else
			ptrGetProgramBinary(program, bufSize, length, binaryFormat, binary);
	}

	void  FunctionWrapper::wrProgramBinary(GLuint program, GLenum binaryFormat, const void *binary, GLsizei length)
	{
		BENCH_GL(bench::programName(program), binaryFormat, length);
		if (m_threaded_wrapper) {
			PoolBufferPointer binaryPtr = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(binary), length);
			BENCH_DATA(upload(binaryPtr));
			executeCommand(GlProgramBinaryCommand::get(program, binaryFormat, binaryPtr, length));
		} else
			ptrProgramBinary(program, binaryFormat, binary, length);
	}

	void FunctionWrapper::wrProgramParameteri(GLuint program, GLenum pname, GLint value)
	{
		BENCH_GL(bench::programName(program), pname, value);
		if (m_threaded_wrapper)
			executeCommand(GlProgramParameteriCommand::get(program, pname, value));
		else
			ptrProgramParameteri(program, pname, value);
	}

	void FunctionWrapper::wrTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height)
	{
		BENCH_GL(target, levels, internalformat, width, height);
		if (m_threaded_wrapper)
			executeCommand(GlTexStorage2DCommand::get(target, levels, internalformat, width, height));
		else
			ptrTexStorage2D(target, levels, internalformat, width, height);
	}

	void FunctionWrapper::wrTextureStorage2D(GLuint texture, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height)
	{
		BENCH_GL(bench::texture(texture), levels, internalformat, width, height);
		if (m_threaded_wrapper)
			executeCommand(GlTextureStorage2DCommand::get(texture, levels, internalformat, width, height));
		else
			ptrTextureStorage2D(texture, levels, internalformat, width, height);
	}

	void  FunctionWrapper::wrTextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels)
	{
		BENCH_GL(bench::texture(texture), level, xoffset, yoffset, width, height, format, type);
		if (m_threaded_wrapper) {
			PoolBufferPointer data;
			int totalBytes = getTextureBytes(format, type, width, height);
			if (totalBytes > 0 && pixels != nullptr) {
				data = OpenGlCommand::m_ringBufferPool.createPoolBuffer(reinterpret_cast<const char*>(pixels), totalBytes);
			}

			if (totalBytes < 0) {
				LOG(LOG_ERROR, "INVALID TEXTURE: format=%d type=%d total=%d", format, type, totalBytes);
			}

			BENCH_DATA(upload(data));
			executeCommand(GlTextureSubImage2DUnbufferedCommand::get(texture, level, xoffset, yoffset,
				width, height, format, type, data));
		} else
			ptrTextureSubImage2D(texture, level, xoffset, yoffset, width, height, format, type, pixels);
	}

	void FunctionWrapper::wrTextureStorage2DMultisample(GLuint texture, GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations)
	{
		BENCH_GL(bench::texture(texture), target, samples, internalformat, width, height, fixedsamplelocations);
		if (m_threaded_wrapper)
			executeCommand(GlTextureStorage2DMultisampleCommand::get(texture, target, samples, internalformat, width, height, fixedsamplelocations));
		else
			ptrTextureStorage2DMultisample(texture, target, samples, internalformat, width, height, fixedsamplelocations);
	}

	void FunctionWrapper::wrTextureParameteri(GLuint texture, GLenum pname, GLint param)
	{
		BENCH_GL(bench::texture(texture), pname, param);
		if (m_threaded_wrapper)
			executeCommand(GlTextureParameteriCommand::get(texture, pname, param));
		else
			ptrTextureParameteri(texture, pname, param);
	}

	void FunctionWrapper::wrTextureParameterf(GLuint texture, GLenum pname, GLfloat param)
	{
		BENCH_GL(bench::texture(texture), pname, param);
		if (m_threaded_wrapper)
			executeCommand(GlTextureParameterfCommand::get(texture, pname, param));
		else
			ptrTextureParameterf(texture, pname, param);
	}

	void FunctionWrapper::wrCreateTextures(GLenum target, GLsizei n, GLuint* textures)
	{
		BENCH_GL(target, n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlCreateTexturesCommand::get(target, n, textures));
		else
			ptrCreateTextures(target, n, textures);
		BENCH_DATA(texture.generated(n, textures));
	}

	void FunctionWrapper::wrCreateBuffers(GLsizei n, GLuint* buffers)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlCreateBuffersCommand::get(n, buffers));
		else
			ptrCreateBuffers(n, buffers);
		BENCH_DATA(bufferName.generated(n, buffers));
	}

	void FunctionWrapper::wrCreateFramebuffers(GLsizei n, GLuint* framebuffers)
	{
		BENCH_GL(n);
		if (m_threaded_wrapper)
			executePriorityCommand(GlCreateFramebuffersCommand::get(n, framebuffers));
		else
			ptrCreateFramebuffers(n, framebuffers);
		BENCH_DATA(framebufferName.generated(n, framebuffers));
	}

	void FunctionWrapper::wrNamedFramebufferTexture(GLuint framebuffer, GLenum attachment, GLuint texture, GLint level)
	{
		BENCH_GL(bench::framebufferName(framebuffer), attachment, bench::texture(texture), level);
		if (m_threaded_wrapper)
			executeCommand(GlNamedFramebufferTextureCommand::get(framebuffer, attachment, texture, level));
		else
			ptrNamedFramebufferTexture(framebuffer, attachment, texture, level);
	}

	void FunctionWrapper::wrDrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type,
		const u16* indices, GLint basevertex)
	{
		BENCH_GL(mode, start, end, count, type, uintptr_t(indices), basevertex);
		if (m_threaded_wrapper)
			executeCommand(GlDrawRangeElementsBaseVertexCommand::get(mode, start, end, count, type, indices, basevertex));
		else
			ptrDrawRangeElementsBaseVertex(mode, start, end, count, type, indices, basevertex);
	}

	void FunctionWrapper::wrFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
	{
		BENCH_GL(target, offset, length);
		if (m_threaded_wrapper)
			executeCommand(GlFlushMappedBufferRangeCommand::get(target, offset, length));
		else
			ptrFlushMappedBufferRange(target, offset, length);
	}

	void FunctionWrapper::wrFinish()
	{
		BENCH_GL();
		if (m_threaded_wrapper)
			executeCommand(GlFinishCommand::get());
		else
			ptrFinish();
	}

	void FunctionWrapper::wrFlush()
	{
		BENCH_GL();
		if (m_threaded_wrapper)
			executeCommand(GlFlushCommand::get());
		else
			ptrFlush();
	}

	void FunctionWrapper::wrCopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border)
	{
		BENCH_GL(target, level, internalformat, x, y, width, height, border);
		if (m_threaded_wrapper)
			executeCommand(GlCopyTexImage2DCommand::get(target, level, internalformat, x, y, width, height, border));
		else
			ptrCopyTexImage2D(target, level, internalformat, x, y, width, height, border);
	}

	void FunctionWrapper::wrDebugMessageCallback(GLDEBUGPROC callback, const void *userParam)
	{
		BENCH_GL(callback != nullptr, userParam != nullptr);
		if (m_threaded_wrapper)
			executeCommand(GlDebugMessageCallbackCommand::get(callback, userParam));
		else
			ptrDebugMessageCallback(callback, userParam);
	}

	void FunctionWrapper::wrDebugMessageControl(GLenum source, GLenum type, GLenum severity, GLsizei count, const GLuint *ids, GLboolean enabled)
	{
		BENCH_GL(source, type, severity, count, enabled);
		BENCH_DATA(bytes(ids, count * sizeof(*ids)));
		if (m_threaded_wrapper)
			executeCommand(GlDebugMessageControlCommand::get(source, type, severity, count, ids, enabled));
		else
			ptrDebugMessageControl(source, type, severity, count, ids, enabled);
	}

	void FunctionWrapper::wrEGLImageTargetTexture2DOES(GLenum target, void* image)
	{
		BENCH_GL(target, bench::handle(image));
		if (m_threaded_wrapper)
			executeCommand(GlEGLImageTargetTexture2DOESCommand::get(target, image));
		else
			ptrEGLImageTargetTexture2DOES(target, image);
	}

	void FunctionWrapper::wrEGLImageTargetRenderbufferStorageOES(GLenum target, void* image)
	{
		BENCH_GL(target, bench::handle(image));
		if (m_threaded_wrapper)
			executeCommand(GlEGLImageTargetRenderbufferStorageOESCommand::get(target, image));
		else
			ptrEGLImageTargetRenderbufferStorageOES(target, image);
	}

#if defined(OS_ANDROID)
	EGLClientBuffer FunctionWrapper::ewrGetNativeClientBufferANDROID(const AHardwareBuffer *buffer)
	{
		BENCH_GL(bench::handle(buffer));
		EGLClientBuffer returnValue;

		if (m_threaded_wrapper)
			executeCommand(EglGetNativeClientBufferANDROIDCommand::get(buffer, returnValue));
		else
			returnValue = ptrGetNativeClientBufferANDROID(buffer);

		return returnValue;
	}

#endif

#ifdef MUPENPLUSAPI
	m64p_error FunctionWrapper::CoreVideo_Init()
	{
		BENCH_GL();
		m64p_error returnValue;
		if (m_threaded_wrapper)
			executeCommand(CoreVideoInitCommand::get(returnValue));
		else
			CoreVideoInitCommand::get(returnValue)->performCommandSingleThreaded();
		return returnValue;
	}

	void FunctionWrapper::CoreVideo_Quit()
	{
		BENCH_GL();
		if (m_threaded_wrapper) {
			executeCommand(CoreVideoQuitCommand::get());
			executeCommand(ShutdownCommand::get());
			texNamePoolDrop();
		}
		else
			CoreVideoQuitCommand::get()->performCommandSingleThreaded();

		m_shutdown = true;

#ifndef GL_DEBUG
		if (m_threaded_wrapper) {
			m_condition.notify_all();
			//m_commandExecutionThread.join();
		}
#endif
	}

	m64p_error FunctionWrapper::CoreVideo_SetVideoMode(int screenWidth, int screenHeight, int bitsPerPixel, m64p_video_mode mode, m64p_video_flags flags)
	{
		BENCH_GL(screenWidth, screenHeight, bitsPerPixel, mode, flags);
		m64p_error returnValue;

		if (m_threaded_wrapper)
			executeCommand(CoreVideoSetVideoModeCommand::get(screenWidth, screenHeight, bitsPerPixel, mode, flags, returnValue));
		else
			CoreVideoSetVideoModeCommand::get(screenWidth, screenHeight, bitsPerPixel, mode, flags, returnValue)->performCommandSingleThreaded();

		return returnValue;
	}

	m64p_error FunctionWrapper::CoreVideo_SetVideoModeWithRate(int screenWidth, int screenHeight, int refreshRate, int bitsPerPixel, m64p_video_mode mode, m64p_video_flags flags)
	{
		BENCH_GL(screenWidth, screenHeight, refreshRate, bitsPerPixel, mode, flags);
		m64p_error returnValue;

		if (m_threaded_wrapper)
			executeCommand(CoreVideoSetVideoModeWithRateCommand::get(screenWidth, screenHeight, refreshRate, bitsPerPixel, mode, flags, returnValue));
		else
			CoreVideoSetVideoModeWithRateCommand::get(screenWidth, screenHeight, refreshRate, bitsPerPixel, mode, flags, returnValue)->performCommandSingleThreaded();

		return returnValue;
	}

	void FunctionWrapper::CoreVideo_GL_SetAttribute(m64p_GLattr attribute, int value)
	{
		BENCH_GL(attribute, value);
		if (m_threaded_wrapper)
			executeCommand(CoreVideoGLSetAttributeCommand::get(attribute, value));
		else
			CoreVideoGLSetAttributeCommand::get(attribute, value)->performCommandSingleThreaded();
	}

	void FunctionWrapper::CoreVideo_GL_GetAttribute(m64p_GLattr attribute, int *value)
	{
		BENCH_GL(attribute);
		if (m_threaded_wrapper)
			executeCommand(CoreVideoGLGetAttributeCommand::get(attribute, value));
		else
			CoreVideoGLGetAttributeCommand::get(attribute, value)->performCommandSingleThreaded();
	}

	void FunctionWrapper::CoreVideo_GL_SwapBuffers()
	{
		BENCH_GL();
#ifdef N64A35_STATS
		n64cnt_frame();
#endif
#ifdef N64A35_PGO_GEN
		{ // A35 fork: instrumented builds dump their profile every 500 swaps (RetroArch gets force-stopped, no atexit)
			static unsigned n; if ((++n % 500) == 0) { static bool named;
				if (!named) { __llvm_profile_set_filename("/data/user/0/com.retroarch/cache/n64pgo-%p.profraw"); named = true; }
				__llvm_profile_write_file(); } }
#endif
		++m_swapBuffersQueued;

		if (m_threaded_wrapper)
			executeCommand(CoreVideoGLSwapBuffersCommand::get([]{ReduceSwapBuffersQueued();}));
		else
			CoreVideoGLSwapBuffersCommand::get([]{ReduceSwapBuffersQueued();})->performCommandSingleThreaded();
	}
#else
	bool FunctionWrapper::windowsStart()
	{
		BENCH_GL();
		bool returnValue;

		if (m_threaded_wrapper)
			executeCommand(WindowsStartCommand::get(returnValue));
		else
			WindowsStartCommand::get(returnValue)->performCommandSingleThreaded();

		return returnValue;
	}

	void FunctionWrapper::windowsStop()
	{
		BENCH_GL();
		if (m_threaded_wrapper) {
			executeCommand(WindowsStopCommand::get());
			executeCommand(ShutdownCommand::get());
			texNamePoolDrop();
		} else
			WindowsStopCommand::get()->performCommandSingleThreaded();

		m_shutdown = true;

#ifndef GL_DEBUG
		if (m_threaded_wrapper) {
			m_condition.notify_all();
			//m_commandExecutionThread.join();
		}
#endif
	}

	void FunctionWrapper::windowsSwapBuffers()
	{
		BENCH_GL();
		++m_swapBuffersQueued;

		if (m_threaded_wrapper)
			executeCommand(WindowsSwapBuffersCommand::get([]{ReduceSwapBuffersQueued(); }));
		else
			WindowsSwapBuffersCommand::get([]{ReduceSwapBuffersQueued(); })->performCommandSingleThreaded();
	}

#endif

	void FunctionWrapper::ReduceSwapBuffersQueued()
	{
		--m_swapBuffersQueued;

		if (m_swapBuffersQueued <= MAX_SWAP) {
			m_condition.notify_all();
		}
	}

	void FunctionWrapper::WaitForSwapBuffersQueued()
	{
		std::unique_lock<std::mutex> lock(m_condvarMutex);

		if (!m_shutdown && m_swapBuffersQueued > MAX_SWAP) {
			m_condition.wait(lock, []{return FunctionWrapper::m_swapBuffersQueued <= MAX_SWAP; });
		}
	}


	int FunctionWrapper::getTextureBytes(GLenum format, GLenum type, int width, int height)
	{
		int components = 0;
		int bytesPerPixel = 0;

		switch (format)
		{
		case GL_RED:
		case GL_RED_INTEGER:
		case GL_STENCIL_INDEX:
		case GL_DEPTH_COMPONENT:
		case GL_LUMINANCE:
			components = 1;
			break;
		case GL_RG:
		case GL_RG_INTEGER:
		case GL_DEPTH_STENCIL:
			components = 2;
			break;
		case GL_RGB:
		case GL_BGR:
		case GL_RGB_INTEGER:
		case GL_BGR_INTEGER:
			components = 3;
			break;
		case GL_RGBA:
		case GL_BGRA:
		case GL_RGBA_INTEGER:
		case GL_BGRA_INTEGER:
			components = 4;
			break;
		default:
			components = -1;
		}

		switch (type)
		{
		case GL_UNSIGNED_BYTE:
		case GL_BYTE:
			bytesPerPixel = components * 1;
			break;
		case GL_UNSIGNED_SHORT:
		case GL_SHORT:
		case GL_HALF_FLOAT:
			bytesPerPixel = components * 2;
			break;
		case GL_UNSIGNED_INT:
		case GL_INT:
		case GL_FLOAT:
			bytesPerPixel = components * 4;
			break;
		case GL_UNSIGNED_BYTE_3_3_2:
		case GL_UNSIGNED_BYTE_2_3_3_REV:
			bytesPerPixel = 1;
			break;
		case GL_UNSIGNED_SHORT_5_6_5:
		case GL_UNSIGNED_SHORT_5_6_5_REV:
		case GL_UNSIGNED_SHORT_4_4_4_4:
		case GL_UNSIGNED_SHORT_4_4_4_4_REV:
		case GL_UNSIGNED_SHORT_5_5_5_1:
		case GL_UNSIGNED_SHORT_1_5_5_5_REV:
			bytesPerPixel = 2;
			break;
		case GL_UNSIGNED_INT_8_8_8_8:
		case GL_UNSIGNED_INT_8_8_8_8_REV:
		case GL_UNSIGNED_INT_10_10_10_2:
		case GL_UNSIGNED_INT_2_10_10_10_REV:
			bytesPerPixel = 4;
			break;
		default:
			bytesPerPixel = -1;
		}

		int textureSize = bytesPerPixel*width*height;

		if (textureSize < 0)
		{
			std::stringstream log;
			log << "Invalid texture params: component=" << std::dec << components
				<< " bytesPerPixel=" << bytesPerPixel
				<< " format=0x" << std::hex << format
				<< " type=0x" << type
				<< " width=" << std::dec << width
				<< " height=" << height
				<< " size=" << bytesPerPixel*width*height;
			LOG(LOG_ERROR, log.str().c_str());
		}

		return textureSize;
	}
}
