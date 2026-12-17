#pragma once

#include <memory>
#include <vector>
#include <mutex>
#include <atomic>
#include <string>
#include <condition_variable>
#include "opengl_ObjectPool.h"
#include "RingBufferPool.h"

namespace opengl {

	class OpenGlCommand : public PoolObject {
	public:
		void performCommandSingleThreaded();

		void performCommand();

		void waitOnCommand();
#ifdef GL_DEBUG
		std::string getFunctionName();
#endif

		virtual bool isTimeToShutdown();

		static RingBufferPool m_ringBufferPool;

	protected:
		OpenGlCommand(bool _synced, bool _logIfSynced, const std::string &_functionName,
			bool _isGlCommand = true);

		virtual void commandToExecute() = 0;

		template<typename Command>
		static Command *getFromPool(int poolId) {
			return OpenGlCommandPool::get().acquire<Command>(poolId);
		}

#ifdef GL_DEBUG
		const bool m_logIfSynced;
		const std::string m_functionName;
		const bool m_isGlCommand;
#endif

	private:
		std::atomic<bool> m_synced;
		bool m_executed;
		std::mutex m_condvarMutex;
		std::condition_variable m_condition;
	};
}
