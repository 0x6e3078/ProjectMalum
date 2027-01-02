"""Hardware pinout and runtime configuration for malum-pico-bmc (Pico WH -> Pi 5)."""

# === Verified Raspberry Pi Pico WH <-> Raspberry Pi 5 Pin Map ===
# Physical Pin 1 = GP0 (UART0 TX) -> Pi 5 J14 Pin 3 (RX)  [or 40-pin Pin 10 / GPIO15]
# Physical Pin 2 = GP1 (UART0 RX) -> Pi 5 J14 Pin 1 (TX)  [or 40-pin Pin 8  / GPIO14]
# Physical Pin 3 = GND            -> Pi 5 J14 Pin 2 (GND) [or 40-pin Pin 6  / GND]
# Physical Pin 4 = GP2 (PWR_BTN)  -> Pi 5 J2 Square Pad (active-low open-drain; NPN/N-MOSFET recommended)
# Physical Pin 5 = GP3 (PWR_SENSE)-> Pi 5 40-pin Pin 1 (3V3_SYS) via 10k series resistor (optional)

UART_ID = 0
UART_TX_PIN = 0          # Physical Pin 1
UART_RX_PIN = 1          # Physical Pin 2
UART_BAUD = 115200
UART_RXBUF_BYTES = 4096

# Power button control (Pi 5 J2 header: 3.3V DA9091 pull-up, active-low to GND)
PWR_BTN_PIN = 2          # Physical Pin 4
# Set True if using an inverting NPN transistor / N-MOSFET (GPIO HIGH turns transistor ON -> pulls J2 LOW).
# Set False if direct-wired open-drain (GPIO OPEN_DRAIN value(0) pulls J2 LOW, value(1) floats Hi-Z).
PWR_BTN_ACTIVE_HIGH_DRIVER = False

# Optional Pi 5 3.3V rail sense (GP3 has no wire on the 10-wire bench).
PWR_SENSE_PIN = 3        # Physical Pin 5 (unwired on 10-wire harness)
PWR_SENSE_ENABLED = False  # Enable only with physically installed sense circuit.

# 10-wire BMC signals (bmc_contract.md):
# GP4 <- Pi GPIO17 heartbeat, GP5 -> GPIO27 open-drain request,
# GP6 <- GPIO22 panic marker, GP7/GP8 <- GPIO23/24 link/trace, GND -> Pi pin 14.
EXPANSION_ENABLED = True
EXPANSION_REQUEST_ENABLED = True
EXPANSION_TRACE_ENABLED = True    # 1 MHz capture mode; borrows GP7/GP8 from link_rx.
LINK_ENABLED = True               # GP7/GP8 PIO+DMA link receiver (works with Wi-Fi).

# Flash black box and automatic restart (OFF by default)
BLACKBOX_DIR = "/blackbox"
AUTO_RESTART_ENABLED = False
AUTO_RESTART_WAIT_MS = 30000

# Timing constants (milliseconds)
PWR_TAP_MS = 250         # Short press: power ON from halt, or OS power-button event
PWR_HARD_OFF_MS = 6500   # Pi 5 PMIC DA9091 force-off threshold (verified 6.5s clean cut)
PWR_CYCLE_GAP_MS = 1800  # Wait between hard-off release and wake tap

# Ring buffer size in RAM for Pi 5 serial log history
RING_BUFFER_BYTES = 32768

# Bounded UART read chunk sizes (avoid large contiguous MicroPython heap allocations)
UART_READ_MAX_BYTES = 2048
UART_READ_MIN_BYTES = 64

# Optional Wi-Fi configuration (leave WIFI_SSID = "" for USB-only mode)
WIFI_SSID = ""
WIFI_PASSWORD = ""
HTTP_PORT = 80
API_TOKEN = ""           # Optional bearer/header token for HTTP endpoints

# Runtime BOOTSEL button polling (0 disables; keep >= 150ms since rp2.bootsel_button briefly pauses XIP)
BOOTSEL_POLL_MS = 200

# RP2040 hardware watchdog (8 s max safe window on RP2040; Ctrl-C clears WATCHDOG CTRL.ENABLE)
WATCHDOG_ENABLED = True
WATCHDOG_TIMEOUT_MS = 8000
WATCHDOG_TASK_MAX_AGE_MS = 3000
