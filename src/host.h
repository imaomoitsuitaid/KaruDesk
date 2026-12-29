#pragma once
#include "common.h"
// Runs the controlled side until stopEv is set. Returns quickly when nothing is connected and idles at ~0 CPU.
void runHost(const Key& psk, HANDLE stopEv, std::vector<std::string> brokers, bool ui, HANDLE busy = nullptr, HANDLE askUpdate = nullptr, HANDLE beat = nullptr /* set every few seconds while all is well */);
