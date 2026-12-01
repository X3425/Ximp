██╗  ██╗██╗███╗   ███╗██████╗
╚██╗██╔╝██║████╗ ████║██╔══██╗
 ╚███╔╝ ██║██╔████╔██║██████╔╝
 ██╔██╗ ██║██║╚██╔╝██║██╔═══╝
██╔╝ ██╗██║██║ ╚═╝ ██║██║
╚═╝  ╚═╝╚═╝╚═╝     ╚═╝╚═╝
--------------------------------
XIMP is a Linux CLI utility for zero-filling and verifying physical HDDs connected via SATA/ATA and SAS. It identifies eligible drives, checks system dependencies and prevents erasing mounted or active disks. After explicit confirmation, it overwrites the entire drive with zeros and verifies the result by reading back every byte.
