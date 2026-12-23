	.set noreorder

#include "pspimport.s"

// Build files
// libchd_0000.o libchd_0001.o libchd_0002.o libchd_0003.o libchd_0004.o libchd_0005.o libchd_0006.o libchd_0007.o libchd_0008.o libchd_0009.o libchd_0010.o libchd_0011.o

#ifdef F_libchd_0000
	IMPORT_START "libchd",0x00090000
#endif
#ifdef F_libchd_0001
	IMPORT_FUNC  "libchd",0x28AB6D5C,chd_data_is_path
#endif
#ifdef F_libchd_0002
	IMPORT_FUNC  "libchd",0x13F1C460,chd_data_open
#endif
#ifdef F_libchd_0003
	IMPORT_FUNC  "libchd",0xDE13CD20,chd_data_close
#endif
#ifdef F_libchd_0004
	IMPORT_FUNC  "libchd",0xC82F4B84,chd_data_sectors
#endif
#ifdef F_libchd_0005
	IMPORT_FUNC  "libchd",0x6FA52301,chd_data_read
#endif
#ifdef F_libchd_0006
	IMPORT_FUNC  "libchd",0xBFB59C0B,chd_data_read_sectors
#endif
#ifdef F_libchd_0007
	IMPORT_FUNC  "libchd",0x1D68FB99,chd_data_set_cache_budget
#endif
#ifdef F_libchd_0008
	IMPORT_FUNC  "libchd",0x60182652,chd_data_set_decoded_cache_budget
#endif
#ifdef F_libchd_0009
	IMPORT_FUNC  "libchd",0x3324D745,chd_data_set_io_cache_budget
#endif
#ifdef F_libchd_0010
	IMPORT_FUNC  "libchd",0xC5047366,chd_data_is_alive
#endif
#ifdef F_libchd_0011
	IMPORT_FUNC  "libchd",0x0FC8FA57,chd_data_kernel_shutdown
#endif
