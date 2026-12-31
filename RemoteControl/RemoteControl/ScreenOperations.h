#pragma once

class Cpacket;

// Capture one primary-screen PNG and send it using the screenshot command.
int SendScreen(const Cpacket& request);
