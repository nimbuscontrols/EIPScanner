//
// Created by Aleksey Timin on 11/18/19.
//

#include "IOConnection.h"
#include "eip/CommonPacketItemFactory.h"
#include "eip/CommonPacket.h"
#include "cip/connectionManager/NetworkConnectionParams.h"
#include "utils/Buffer.h"
#include "utils/Logger.h"

#include <algorithm>
#include <cmath>

namespace eipScanner {
	using utils::Logger;
	using utils::LogLevel;
	using utils::Buffer;
	using eip::CommonPacket;
	using eip::CommonPacketItemFactory;
	using cip::connectionManager::NetworkConnectionParams;

	IOConnection::IOConnection()
			: _o2tNetworkConnectionId{0}
			, _t2oNetworkConnectionId{0}
			, _o2tAPI{0}
			, _t2oAPI{0}
			, _o2tDataSize{0}
			, _t2oDataSize{0}
			, _o2tFixedSize(true)
			, _t2oFixedSize(true)
			, _o2tTimer{0}
			, _t2o_timer{0}
			, _connectionTimeoutMultiplier{0}
			, _connectionTimeoutCount{0}
			, _o2tSequenceNumber{0}
			, _t2oSequenceNumber{0}
			, _serialNumber{0}
			, _transportTypeTrigger{0}
			, _o2tRealTimeFormat{0}
			, _t2oRealTimeFormat{0}
			, _sequenceValueCount{0}
			, _connectionPath(0)
			, _originatorVendorId{0}
			, _originatorSerialNumber{0}
			, _outputData()
			, _receiveDataHandle([](auto, auto, auto) {})
			, _closeHandle([]() {})
			, _sendDataHandle([](auto) {})
			, _isOpen(false)
			, _lastHandleTime(std::chrono::steady_clock::now()) {
	}

	IOConnection::~IOConnection() = default;

	void IOConnection::setDataToSend(const std::vector<uint8_t> &data) {
		std::lock_guard<std::mutex> guard(_handlerMutex);
		_outputData = data;
	}

	void IOConnection::setReceiveDataListener(ReceiveDataHandle handle) {
		std::lock_guard<std::mutex> guard(_handlerMutex);
		_receiveDataHandle = std::move(handle);
	}

	void IOConnection::setSendDataListener(SendDataHandle handle) {
		std::lock_guard<std::mutex> guard(_handlerMutex);
		_sendDataHandle = std::move(handle);
	}

	void IOConnection::setCloseListener(CloseHandle handle) {
		std::lock_guard<std::mutex> guard(_handlerMutex);
		_closeHandle = std::move(handle);
	}

	void IOConnection::notifyReceiveData(const std::vector<uint8_t> &data) {
		Buffer buffer(data);
		cip::CipUdint runtimeHeader = 0;
		cip::CipUint sequenceValueCount = 0;

		if (_t2oRealTimeFormat) {
			buffer >> runtimeHeader;
		}

		if ((_transportTypeTrigger & NetworkConnectionParams::CLASS1) > 0
			|| (_transportTypeTrigger & NetworkConnectionParams::CLASS3) > 0) {
			buffer >> sequenceValueCount;
		}

		std::vector<uint8_t> ioData(data.begin() + buffer.pos(), data.end());
		if (_t2oFixedSize && ioData.size() != _t2oDataSize) {
			Logger(LogLevel::WARNING) << "Connection T2O_ID=" << _t2oNetworkConnectionId
				<< " has fixed size " << _t2oDataSize << " bytes but " << ioData.size()
				<< " bytes were received. Ignore this data.";
		} else {
			_connectionTimeoutCount = 0;
			// Copied out so the handler runs without the lock held: it belongs to
			// the owner and may take locks of its own.
			ReceiveDataHandle handle;
			{
				std::lock_guard<std::mutex> guard(_handlerMutex);
				handle = _receiveDataHandle;
			}
			handle(runtimeHeader, sequenceValueCount, ioData);
		}
	}

	std::chrono::microseconds IOConnection::timeToNextSend() {
		auto now = std::chrono::steady_clock::now();
		auto sinceLastHandle =
			std::chrono::duration_cast<std::chrono::microseconds>(now - _lastHandleTime);
		auto periodInMicroS = sinceLastHandle.count();
		std::lock_guard<std::mutex> guard(_sendMutex);
		// Full microsecond resolution: flooring this to whole milliseconds made
		// the poller wake immediately for the last <1ms of every window and
		// busy-spin through it.
		auto remainingInMicroS = static_cast<int64_t>(_o2tAPI)
				- (static_cast<int64_t>(_o2tTimer) + periodInMicroS);
		return std::chrono::microseconds(std::max<int64_t>(remainingInMicroS, 0));
	}

	bool IOConnection::notifyTick() {
		auto now = std::chrono::steady_clock::now();
		auto sinceLastHandle = std::chrono::duration_cast<std::chrono::microseconds>(now - _lastHandleTime);

		auto periodInMicroS = sinceLastHandle.count();
		_connectionTimeoutCount += periodInMicroS;
		if (!_isOpen) {
			return false;
		}
		if (_connectionTimeoutCount > _connectionTimeoutMultiplier * _t2oAPI) {
			Logger(LogLevel::WARNING) << "Connection T2O_ID=" << _t2oNetworkConnectionId << " is closed by timeout";
			CloseHandle handle;
			{
				std::lock_guard<std::mutex> guard(_handlerMutex);
				handle = _closeHandle;
			}
			handle();
			return false;
		}

		_lastHandleTime = now;

		std::lock_guard<std::mutex> guard(_sendMutex);
		_o2tTimer += periodInMicroS;
		// A small slack covers select() wake-up and scheduling overhead; the
		// wait itself has microsecond resolution, so a marginally-early wake
		// just sleeps out the remainder instead of spinning.
		if (_o2tTimer + 100 >= _o2tAPI) {
			sendOutputFrame();
		}

		return true;
	}

	bool IOConnection::sendNow() {
		if (!_isOpen) {
			return false;
		}
		std::lock_guard<std::mutex> guard(_sendMutex);
		sendOutputFrame();
		return true;
	}

	void IOConnection::sendOutputFrame() {
		_o2tSequenceNumber++;
		CommonPacket commonPacket;
		CommonPacketItemFactory factory;
		commonPacket << factory.createSequenceAddressItem(_o2tNetworkConnectionId, _o2tSequenceNumber);

		Buffer buffer;
		if ((_transportTypeTrigger & NetworkConnectionParams::CLASS1) > 0
			|| (_transportTypeTrigger & NetworkConnectionParams::CLASS3) > 0) {
			buffer << ++_sequenceValueCount;
		}

		if (_o2tRealTimeFormat) {
			cip::CipUdint header = 1; //TODO: Always RUN
			buffer << header;
		}

		_o2tTimer = 0;
		// The send handler mutates the output buffer in place, so it runs
		// with the lock held and must not call back into this connection.
		// The outputs are then snapshotted so the app can keep writing them
		// while this frame is serialized and sent.
		std::vector<uint8_t> outputData;
		{
			std::lock_guard<std::mutex> guard(_handlerMutex);
			_sendDataHandle(_outputData);
			outputData = _outputData;
		}
		if (_o2tFixedSize && outputData.size() != _o2tDataSize)  {
			Logger(LogLevel::WARNING) << "Connection O2T_ID=" << _o2tNetworkConnectionId
									  << " has fixed size " << _o2tDataSize << " bytes but " << outputData.size()
									  << " bytes are to send. Don't send this data.";
		} else {
			buffer << outputData;
			commonPacket << factory.createConnectedDataItem(buffer.data());

			_socket->Send(commonPacket.pack());
		}
	}
}
