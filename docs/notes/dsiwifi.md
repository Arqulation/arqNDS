# The DSi's own wifi chip (src/dsiwifi.c)

Source: GBATEK ("DSi SD/MMC I/O Ports", "DSi SDIO", "DSi Atheros Wifi" and its chapters on the mailbox
headers, the boot loader's and the firmware's commands and events), and what titles do with it. melonDS
was read for notes on the first messages after the firmware starts, which GBATEK doesn't describe.

- The controller at 4004A00h is a second one of the eMMC's kind (`sdmmc.c` serves both), with IF2 bits
  10 and 11 and NDMA start mode 9. The chip is on its port 0 and answers CMD3, 5, 7, 52 and 53.
- The chip's own processor isn't emulated: its firmware's side of the conversation is. The launcher
  leaves the firmware running, and says so at 20005E0h, which the direct boot fills in. Titles reset the
  chip all the same and go through the boot loader: they set a few variables and start the firmware.
- After its start the firmware sends message 1 (10 credits of 1544 bytes, 22 endpoints). The title asks
  for five services (message 2: 100h commands, 101h to 104h packets by priority), each answered with its
  endpoint (message 3), and ends with message 4, which the ready and region events answer.
- Everything the chip sends arrives 100 us later, padded to 80h bytes, and holds its interrupt line until
  the mailbox is empty.
- Titles scan a channel at a time, 2412 to 2472 MHz, probing for a name in a connection entry first. The
  access point (2437 MHz) is heard one channel (5 MHz) to either side too, as radios are.
- NDS_WIFILOG=1 logs the conversation.
