# SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
# SPDX-License-Identifier: GPL-2.0-only

# LiteKVM zero-config layer: device identity, trust store, pairing crypto,
# mDNS discovery/advertising, PIN pairing protocol.

find_package(OpenSSL ${REQUIRED_OPENSSL_VERSION} REQUIRED COMPONENTS Crypto)

add_library(litekvm STATIC
  AutoConnect.cpp
  AutoConnect.h
  AutoStart.cpp
  AutoStart.h
  DeviceIdentity.cpp
  DeviceIdentity.h
  PairingCrypto.cpp
  PairingCrypto.h
  RoleNegotiation.cpp
  RoleNegotiation.h
  TrustStore.cpp
  TrustStore.h
  DiscoveryService.cpp
  DiscoveryService.h
  LayoutSync.cpp
  LayoutSync.h
  MdnsAdvertiser.cpp
  MdnsAdvertiser.h
  PairingService.cpp
  PairingService.h
  ClipFileChunk.cpp
  ClipFileChunk.h
  ClipFileTransfer.cpp
  ClipFileTransfer.h
  ClipFileService.cpp
  ClipFileService.h
  ClipboardFileBridge.cpp
  ClipboardFileBridge.h
  LanNic.cpp
  LanNic.h
  ClipRoute.h
  ElevatedCore.cpp
  ElevatedCore.h
)

target_include_directories(litekvm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(litekvm
  PUBLIC common OpenSSL::Crypto Qt6::Core Qt6::Network Qt6::Gui
)

if(WIN32)
  target_link_libraries(litekvm PRIVATE crypt32)
endif()
