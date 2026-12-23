#ifndef _CVP_COMPAT_618_SECURE_BUFFER_H_
#define _CVP_COMPAT_618_SECURE_BUFFER_H_

#include <linux/types.h>

#define PERM_EXEC		0x1
#define PERM_WRITE		0x2
#define PERM_READ		0x4

#define VMID_HLOS		0x3
#define VMID_CP_TOUCH		0x8
#define VMID_CP_BITSTREAM	0x9
#define VMID_CP_PIXEL		0xA
#define VMID_CP_NON_PIXEL	0xB
#define VMID_CP_CAMERA		0xD
#define VMID_HLOS_FREE		0xE
#define VMID_MSS_MSA		0xF
#define VMID_CP_SEC_DISPLAY	0x11
#define VMID_CP_APP		0x12
#define VMID_CP_CAMERA_PREVIEW	0x1D
#define VMID_CP_CDSP		0x1E
#define VMID_CP_CVP		0x1F

static inline int hyp_assign_phys(phys_addr_t addr, u64 size,
		u32 *source_vm_list, int source_nelems,
		int *dest_vm_list, int *dest_perms, int dest_nelems)
{
	return 0;
}

#endif
