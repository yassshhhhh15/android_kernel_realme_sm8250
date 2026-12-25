// SPDX-License-Identifier: GPL-2.0-only

static int qseecom_validate_cma_buffer(struct dma_buf *dmabuf,
				     struct sg_table *sgt)
{
	struct scatterlist *sg = sgt->sgl;
	bool is_secure = ion_qseecom_secure_buffer(dmabuf);

	if ((!ion_qseecom_cma_buffer(dmabuf) && !is_secure) || !sg ||
	    sgt->orig_nents != 1 || sgt->nents != 1 || sg->offset ||
	    dmabuf->size != sg->length || sg_dma_len(sg) != sg->length ||
	    sg_dma_address(sg) != sg_phys(sg) ||
	    (!is_secure && !sm8250_qtee_shmbridge_contains(sg_phys(sg), sg->length)))
		return -EACCES;

	return 0;
}
