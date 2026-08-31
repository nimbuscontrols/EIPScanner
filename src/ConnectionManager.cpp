//
// Created by Aleksey Timin on 11/18/19.
//
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <random>

#include "ConnectionManager.h"
#include "eip/CommonPacket.h"
#include "cip/connectionManager/ForwardOpenRequest.h"
#include "cip/connectionManager/ForwardCloseRequest.h"
#include "cip/connectionManager/LargeForwardOpenRequest.h"
#include "cip/connectionManager/ForwardOpenResponse.h"
#include "cip/connectionManager/NetworkConnectionParams.h"
#include "cip/connectionManager/NetworkConnectionParametersBuilder.h"
#include "utils/Logger.h"
#include "utils/Buffer.h"

namespace eipScanner {
	using namespace cip::connectionManager;
	using namespace utils;
	using cip::MessageRouterResponse;
	using cip::EPath;
	using cip::GeneralStatusCodes;
	using eip::CommonPacket;
	using sockets::UDPSocket;
	using sockets::UDPBoundSocket;
	using sockets::BaseSocket;

	enum class ConnectionManagerServiceCodes : cip::CipUsint {
		FORWARD_OPEN = 0x54,
		LARGE_FORWARD_OPEN = 0x5B,
		FORWARD_CLOSE = 0x4E
	};

	ConnectionManager::ConnectionManager(bool bindAny)
		: ConnectionManager(std::make_shared<MessageRouter>(), bindAny){
	}

	ConnectionManager::ConnectionManager(const MessageRouter::SPtr& messageRouter, bool bindAny)
		: _messageRouter(messageRouter)
		, _bindAny(bindAny)
		, _connectionMap(){

		std::random_device rd;
		std::uniform_int_distribution<cip::CipUint> dist(0, std::numeric_limits<cip::CipUint>::max());
		_incarnationId = dist(rd);
	}

	ConnectionManager::~ConnectionManager() = default;

	IOConnection::WPtr
	ConnectionManager::forwardOpen(const SessionInfoIf::SPtr& si, ConnectionParameters connectionParameters, bool isLarge) {
		static std::atomic<int> serialNumberCount{0};
		connectionParameters.connectionSerialNumber = ++serialNumberCount;

		NetworkConnectionParametersBuilder o2tNCP(connectionParameters.o2tNetworkConnectionParams, isLarge);
		NetworkConnectionParametersBuilder t2oNCP(connectionParameters.t2oNetworkConnectionParams, isLarge);

		if (o2tNCP.getConnectionType() == NetworkConnectionParametersBuilder::MULTICAST) {
			static std::atomic<cip::CipUint> idCount{static_cast<cip::CipUint>(_incarnationId << 16)};
			connectionParameters.o2tNetworkConnectionId = ++idCount;
		}

		if (t2oNCP.getConnectionType() == NetworkConnectionParametersBuilder::P2P) {
			static std::atomic<cip::CipUdint> idCount{static_cast<cip::CipUdint>(_incarnationId << 16)};
			connectionParameters.t2oNetworkConnectionId = ++idCount;
		}

		auto o2tSize = o2tNCP.getConnectionSize();
		auto t2oSize = t2oNCP.getConnectionSize();

		connectionParameters.connectionPathSize = (connectionParameters.connectionPath .size() / 2)
				+ (connectionParameters.connectionPath.size() % 2);

		if ((connectionParameters.transportTypeTrigger & NetworkConnectionParams::CLASS1) > 0
			|| (connectionParameters.transportTypeTrigger & NetworkConnectionParams::CLASS3) > 0) {
			connectionParameters.o2tNetworkConnectionParams += 2;
			connectionParameters.t2oNetworkConnectionParams += 2;
		}

		if (connectionParameters.o2tRealTimeFormat) {
			connectionParameters.o2tNetworkConnectionParams += 4;
		}

		if (connectionParameters.t2oRealTimeFormat) {
			connectionParameters.t2oNetworkConnectionParams += 4;
		}

		MessageRouterResponse messageRouterResponse;
		if (isLarge) {
			LargeForwardOpenRequest request(connectionParameters);
			messageRouterResponse = _messageRouter->sendRequest(si,
				static_cast<cip::CipUsint>(ConnectionManagerServiceCodes::LARGE_FORWARD_OPEN),
				EPath(6, 1), request.pack(), {});
		} else {
			ForwardOpenRequest request(connectionParameters);
			messageRouterResponse = _messageRouter->sendRequest(si,
				static_cast<cip::CipUsint>(ConnectionManagerServiceCodes::FORWARD_OPEN),
				EPath(6, 1), request.pack(), {});
		}

		IOConnection::SPtr ioConnection;
		if (messageRouterResponse.getGeneralStatusCode() == GeneralStatusCodes::SUCCESS) {
			ForwardOpenResponse response;
			response.expand(messageRouterResponse.getData());

			Logger(LogLevel::INFO) << "Open IO connection O2T_ID=" << response.getO2TNetworkConnectionId()
				<< " T2O_ID=" << response.getT2ONetworkConnectionId()
				<< " SerialNumber " << response.getConnectionSerialNumber()
				<< " O2T_API=" << response.getO2TApi() << "us"
				<< " T2O_API=" << response.getT2OApi() << "us";

			// The connection ticks at the API the target granted, not the RPI we
			// requested. If the target rounds up, every latency budgeted on the
			// requested RPI scales silently, so a mismatch is worth a warning.
			if (response.getO2TApi() != connectionParameters.o2tRPI
				|| response.getT2OApi() != connectionParameters.t2oRPI) {
				Logger(LogLevel::WARNING) << "Target adjusted the requested packet intervals:"
					<< " O2T " << connectionParameters.o2tRPI << "us -> " << response.getO2TApi() << "us,"
					<< " T2O " << connectionParameters.t2oRPI << "us -> " << response.getT2OApi() << "us";
			}

			ioConnection.reset(new IOConnection());
			ioConnection->_o2tNetworkConnectionId = response.getO2TNetworkConnectionId();
			ioConnection->_t2oNetworkConnectionId = response.getT2ONetworkConnectionId();
			ioConnection->_o2tAPI = response.getO2TApi();
			ioConnection->_t2oAPI = response.getT2OApi();
			ioConnection->_connectionTimeoutMultiplier = 4 << connectionParameters.connectionTimeoutMultiplier;
			ioConnection->_serialNumber = response.getConnectionSerialNumber();
			ioConnection->_transportTypeTrigger = connectionParameters.transportTypeTrigger;
			ioConnection->_o2tRealTimeFormat = connectionParameters.o2tRealTimeFormat;
			ioConnection->_t2oRealTimeFormat = connectionParameters.t2oRealTimeFormat;
			ioConnection->_connectionPath = connectionParameters.connectionPath;
			ioConnection->_originatorVendorId = connectionParameters.originatorVendorId;
			ioConnection->_originatorSerialNumber = connectionParameters.originatorSerialNumber;

			ioConnection->_o2tDataSize = o2tSize;
			ioConnection->_t2oDataSize = t2oSize;
			ioConnection->_o2tFixedSize = (o2tNCP.getType() == NetworkConnectionParametersBuilder::FIXED);
			ioConnection->_t2oFixedSize = (t2oNCP.getType() == NetworkConnectionParametersBuilder::FIXED);

			const eip::CommonPacketItem::Vec &additionalItems = messageRouterResponse.getAdditionalPacketItems();
			auto o2tSockAddrInfo = std::find_if(additionalItems.begin(), additionalItems.end(),
					[](auto item) { return item.getTypeId() == eip::CommonPacketItemIds::O2T_SOCKADDR_INFO; });

			if (o2tSockAddrInfo != additionalItems.end()) {
				Buffer sockAddrBuffer(o2tSockAddrInfo->getData());
				sockets::EndPoint endPoint("",0);
				sockAddrBuffer >> endPoint;

				if (endPoint.getHost() == "0.0.0.0") {
					ioConnection->_socket = std::make_unique<UDPSocket>(
							si->getRemoteEndPoint().getHost(), endPoint.getPort());
				} else {
					ioConnection->_socket = std::make_unique<UDPSocket>(endPoint);
				}

			} else {
				ioConnection->_socket = std::make_unique<UDPSocket>(si->getRemoteEndPoint().getHost(), EIP_DEFAULT_IMPLICIT_PORT);
			}

			Logger(LogLevel::INFO) << "Open UDP socket to send data to "
					<< ioConnection->_socket->getRemoteEndPoint().toString();
			ioConnection->_isOpen = true;

			findOrCreateSocket(sockets::EndPoint(si->getLocalEndPoint().getHost(), EIP_DEFAULT_IMPLICIT_PORT));

			std::lock_guard<std::mutex> guard(_connectionMutex);
			auto result = _connectionMap
					.insert(std::make_pair(response.getT2ONetworkConnectionId(), ioConnection));
			if (!result.second) {
				Logger(LogLevel::ERROR)
					<< "Connection with T2O_ID=" << response.getT2ONetworkConnectionId()
					<< " already exists.";
			}
		} else {
			logGeneralAndAdditionalStatus(messageRouterResponse);
		}

		return ioConnection;
	}

	IOConnection::WPtr
	ConnectionManager::largeForwardOpen(const SessionInfoIf::SPtr& si, ConnectionParameters connectionParameters) {
		return forwardOpen(si, connectionParameters, true);
	}

	void ConnectionManager::forwardClose(const SessionInfoIf::SPtr& si, const IOConnection::WPtr& ioConnection) {
		if (auto ptr = ioConnection.lock()) {
			ptr->_isOpen = false;  // final removal done on next call to handleConnections()
			ForwardCloseRequest request;

			request.setConnectionPath(ptr->_connectionPath);
			request.setConnectionSerialNumber(ptr->_serialNumber);
			request.setOriginatorVendorId(ptr->_originatorVendorId);
			request.setOriginatorSerialNumber(ptr->_originatorSerialNumber);

			Logger(LogLevel::INFO) << "Close connection connection T2O_ID="
					<< ptr->_t2oNetworkConnectionId;

			auto messageRouterResponse = _messageRouter->sendRequest(si,
					static_cast<cip::CipUsint>(ConnectionManagerServiceCodes::FORWARD_CLOSE),
					EPath(6, 1), request.pack());

			if (messageRouterResponse.getGeneralStatusCode() != GeneralStatusCodes::SUCCESS) {
				Logger(LogLevel::WARNING)
					<< "Failed to close the connection in target with error=0x"
					<< std::hex
					<< messageRouterResponse.getGeneralStatusCode()
					<< ". But the connection is removed from ConnectionManager anyway";
			}
		} else {
			Logger(LogLevel::WARNING) << "Attempt to close an already closed connection";
		}
	}

	void ConnectionManager::handleConnections(std::chrono::milliseconds timeout) {
		std::vector<BaseSocket::SPtr > sockets;
		{
			std::lock_guard<std::mutex> guard(_socketMutex);
			std::transform(_socketMap.begin(), _socketMap.end(), std::back_inserter(sockets), [](auto entry) {
				auto fd = entry.second->getSocketFd();
				(void) fd;
				return entry.second;
			});
		}

		std::vector<std::pair<cip::CipUdint, IOConnection::SPtr>> connections;
		{
			std::lock_guard<std::mutex> guard(_connectionMutex);
			connections.reserve(_connectionMap.size());
			for (auto& entry : _connectionMap) {
				connections.emplace_back(entry.first, entry.second);
			}
		}

		// Adjust the timeout to the next predicted output tick
		std::chrono::microseconds min_timeout(timeout);
		for (auto& entry : connections) {
			auto timeToNextSend = entry.second->timeToNextSend();
			if (min_timeout > timeToNextSend) {
				min_timeout = timeToNextSend;
			}
		}

		// Blocks for up to min_timeout, so it must not hold either lock.
		BaseSocket::select(sockets, min_timeout);

		// Ticks run on a snapshot, without _connectionMutex: a timed-out
		// connection invokes its close handler from notifyTick, and that
		// handler must not stall forwardOpen or the receive dispatch of the
		// healthy connections while it talks to a device that just went quiet.
		std::vector<cip::CipUdint> connectionsToClose;
		for (auto& entry : connections) {
			if (!entry.second->notifyTick()) {
				connectionsToClose.push_back(entry.first);
			}
		}

		if (!connectionsToClose.empty()) {
			std::lock_guard<std::mutex> guard(_connectionMutex);
			for (auto& id : connectionsToClose) {
				_connectionMap.erase(id);
			}
		}
	}

	UDPBoundSocket::SPtr ConnectionManager::findOrCreateSocket(const sockets::EndPoint& endPoint) {
		std::lock_guard<std::mutex> guard(_socketMutex);
		auto socket = _socketMap.find(endPoint);
		if (socket == _socketMap.end()) {
			auto addr = endPoint.getAddr();
			if (_bindAny) {
				addr.sin_addr.s_addr = INADDR_ANY;
			}
			auto newSocket = std::make_shared<UDPBoundSocket>(sockets::EndPoint(addr));
			_socketMap[endPoint] = newSocket;
			newSocket->setBeginReceiveHandler([](sockets::BaseSocket& sock) {
			  (void) sock;
				Logger(LogLevel::DEBUG) << "Received something";
			});

			newSocket->setBeginReceiveHandler([this](BaseSocket& sock) {
				auto recvData = sock.Receive(8192);
				CommonPacket commonPacket;
				commonPacket.expand(recvData);

				// TODO: Check TypeIDs and sequence of the packages
				Buffer buffer(commonPacket.getItems().at(0).getData());
				cip::CipUdint connectionId;
				buffer >> connectionId;
				Logger(LogLevel::DEBUG) << "Received data from connection T2O_ID=" << connectionId;

				IOConnection::SPtr io_ptr;
				{
					std::lock_guard<std::mutex> guard(_connectionMutex);
					auto io = _connectionMap.find(connectionId);
					if (io != _connectionMap.end()) {
						io_ptr = io->second;
					}
				}
				if (io_ptr && io_ptr->_isOpen) {
					io_ptr->notifyReceiveData(commonPacket.getItems().at(1).getData());
				} else {
					Logger(LogLevel::INFO) << "Received data from unknown connection T2O_ID=" << connectionId;
				}
			});

			return newSocket;
		}

		return socket->second;
	}

	bool ConnectionManager::hasOpenConnections() const {
		std::lock_guard<std::mutex> guard(_connectionMutex);
		return !_connectionMap.empty();
	}
}
