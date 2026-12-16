#pragma once

// Industry v0.1, routed circuits at the bottom of the schematic.
// Industry CN2 and base CN2 mate pin-for-pin.
namespace industry::pins {
constexpr int consoleTx = 58;
constexpr int consoleRx = 59;

constexpr int phyInterrupt = 4;  // CN2.37, active low, polled by the driver via MDIO
constexpr int phyMdc = 5;        // CN2.36
constexpr int phyMdio = 6;       // CN2.35
constexpr int phyReset = 7;      // CN2.34, active low
constexpr int ethTxd0 = 8;       // CN2.21 through .26 in signal order
constexpr int ethTxd1 = 9;
constexpr int ethTxd2 = 10;
constexpr int ethTxd3 = 11;
constexpr int ethTxCtl = 12;
constexpr int ethTxClk = 13;
constexpr int ethRxClk = 14;     // CN2.14 through .19 in signal order
constexpr int ethRxCtl = 15;
constexpr int ethRxd3 = 16;
constexpr int ethRxd2 = 17;
constexpr int ethRxd1 = 18;
constexpr int ethRxd0 = 19;

constexpr int lcdReset = 47;    // CN2.49 -> FPC2.17
constexpr int lcdSck = 53;      // CN2.47 -> FPC2.16
constexpr int lcdDc = 54;       // CN2.46 -> FPC2.15
constexpr int lcdCs = 55;       // CN2.45 -> FPC2.14
constexpr int lcdMosi = 56;     // CN2.44 -> FPC2.13
constexpr int lcdMiso = 57;     // CN2.43 -> FPC2.12
constexpr int lcdBacklight = 46; // CN2.50 -> Q2, active high

// FT6336: board::sda/scl -> FPC3.2/.3 and EXIO0 -> FPC3.5 (TP_RST).
constexpr int touchInterrupt = 38; // CN2.4 -> FPC3.4, active low
constexpr int relayControl = 3;    // CN2.38 LCD_R3 -> RELAY_CTL, active low

// Native USB pads, no GPIO matrix route. U7 VBUS enable is pulled to +5 V.
constexpr int usbDnConnectorPin = 11;
constexpr int usbDpConnectorPin = 12;

constexpr int canTx = 45;   // CN2.51
constexpr int canRx = 44;   // CN2.52, requires a 3.3 V-safe RX path
constexpr int rs485Rx = 42; // CN2.53, requires a 3.3 V-safe RX path
constexpr int rs485Tx = 40; // CN2.54, Q3 derives direction from TX
}
