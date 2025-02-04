include_directories(${CMAKE_CURRENT_LIST_DIR})

set(SOURCE_FILES
        cip/connectionManager/ForwardCloseRequest.cpp
        cip/connectionManager/ForwardOpenRequest.cpp
        cip/connectionManager/LargeForwardOpenRequest.cpp
        cip/connectionManager/ForwardOpenResponse.cpp
        cip/connectionManager/NetworkConnectionParametersBuilder.cpp

        cip/CipRevision.cpp
        cip/EPath.cpp
        cip/MessageRouterRequest.cpp
        cip/MessageRouterResponse.cpp
        cip/CipString.cpp

        eip/CommonPacket.cpp
        eip/CommonPacketItem.cpp
        eip/CommonPacketItemFactory.cpp
        eip/EncapsPacket.cpp
        eip/EncapsPacketFactory.cpp

        fileObject/FileObjectEmptyState.cpp
        fileObject/FileObjectLoadedState.cpp
        fileObject/FileObjectNonExistentState.cpp
        fileObject/FileObjectState.cpp
        fileObject/FileObjectUploadInProgressState.cpp

        sockets/BaseSocket.cpp
        sockets/EndPoint.cpp
        sockets/TCPSocket.cpp
        sockets/UDPBoundSocket.cpp
        sockets/UDPSocket.cpp
        sockets/Platform.cpp

        utils/Logger.cpp
        utils/Buffer.cpp

        BaseObject.cpp
        ConnectionManager.cpp
        DiscoveryManager.cpp
        FileObject.cpp
        IdentityObject.cpp
        IOConnection.cpp
        MessageRouter.cpp
        ParameterObject.cpp
        SessionInfo.cpp)

# if vendor scripts are enabled
if(ENABLE_VENDOR_SRC)
	add_subdirectory(vendor)
endif()

if(BUILD_SHARED_LIBS)
        add_library(EIPScanner SHARED ${SOURCE_FILES} ${VENDOR_FILES})
else()
        add_library(EIPScanner STATIC ${SOURCE_FILES} ${VENDOR_FILES})
endif()

if(WIN32)
	target_link_libraries(EIPScanner ws2_32)
endif()

set_target_properties(
        EIPScanner
        PROPERTIES
        VERSION ${EIPSCANNER_FULL_VERSION}
        SOVERSION ${EIPSCANNER_MAJOR_VERSION})

set_target_properties(EIPScanner PROPERTIES EXPORT_NAME eipscanner)

install(TARGETS EIPScanner
        EXPORT EIPScanner
        LIBRARY
            DESTINATION lib
        ARCHIVE
            DESTINATION lib)

install(DIRECTORY ${PROJECT_SOURCE_DIR}/src/
        DESTINATION include/EIPScanner
        FILES_MATCHING PATTERN "*.h*")


include(CMakePackageConfigHelpers)
configure_package_config_file(
        ../cmake/EIPScannerConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/EIPScannerConfig.cmake
        INSTALL_DESTINATION lib/cmake/eipscanner
)

write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/EIPScannerConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
)

install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/EIPScannerConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/EIPScannerConfigVersion.cmake
        DESTINATION lib/cmake/eipscanner
)

install(EXPORT EIPScanner
        FILE EIPScannerTargets.cmake
        NAMESPACE eipscanner::
        DESTINATION lib/cmake/eipscanner
)
        