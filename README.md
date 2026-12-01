# XIMP

XIMP is a simple, user-friendly Linux CLI utility for zero-filling and verifying physical HDDs connected via SATA/ATA and SAS.

Designed to keep disk wiping straightforward and easy to understand, XIMP helps identify eligible drives, checks system dependencies, and protects against accidentally selecting mounted or active disks.

Once confirmed by the user, XIMP overwrites the entire selected drive with zeros and verifies the result by reading back every byte.

### Important

XIMP performs destructive operations. All data on the selected drive will be permanently overwritten, so make sure you select the correct device and back up any important files before proceeding.

Use XIMP at your own discretion and responsibility. The software is provided "AS IS", without warranties of any kind.
