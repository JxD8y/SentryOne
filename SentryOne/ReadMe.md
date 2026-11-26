# SentryOne is a Volume Level Disk Encryption utility
## Same as bitlocker but with more bugs 

### 3 Projects: Driver , Service , Gui; the driver is the main component/ handling irqls and encryption with BCrypt 
### the Service spawns in boot time and is the main interface to driver and commands the encryption and decryption
### the GUI is only the password prompt and a simple trybar icon

## Im more persistent than you think! i tried to use WDF was not happy with it , switch back to RAW wdm and working on a simple XOR based encryption on disk
