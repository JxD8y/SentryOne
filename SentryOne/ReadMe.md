# SentryOne is a Volume Level Disk Encryption utility
## Same as bitlocker but with more bugs 

### 3 Projects: Driver , Service , Gui; the driver is the main component/ handling irqls and encryption with BCrypt 
### the Service spawns in boot time and is the main interface to driver and commands the encryption and decryption
### the GUI is only the password prompt and a simple trybar icon

