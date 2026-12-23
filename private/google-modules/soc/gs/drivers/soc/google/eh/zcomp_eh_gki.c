// SPDX-License-Identifier: GPL-2.0
/*
 * "lz77eh" compression backend for the GKI zram driver: Emerald Hill
 * hardware compression (6.18 port of the Pixel zram_gs/zcomp_eh pair).
 *
 * zram's backend interface is synchronous per page while EH compresses
 * asynchronously: a request is queued and the caller sleeps until the EH
 * completion callback has copied the result. Decompression is synchronous
 * in the EH driver already. Anything EH does not return as compressed data
 * (raw copy, incompressible, zero page, error) is reported as a page-sized
 * result, so zram stores the page uncompressed instead of failing the write.
 *
 * EH reads and writes buffers by physical address, so they must be in the
 * linear map. zram does not guarantee that: with compressed_writeback it
 * decompresses a slot read back from the backing device into the stream's
 * vmalloc'ed local_copy. Such buffers go through a per-stream bounce page.
 */

#include <linux/completion.h>
#include <linux/eh.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/string.h>

#include "zcomp.h"

struct zcomp_eh_req {
	struct completion done;
	unsigned char *dst;
	size_t dst_len;		/* in: capacity, out: result length */
};

static void zcomp_eh_compress_done(int compr_result, void *data, unsigned int size,
				   void *priv)
{
	struct zcomp_eh_req *req = priv;

	if (!compr_result && data && size && size < PAGE_SIZE && size <= req->dst_len) {
		memcpy(req->dst, data, size);
		req->dst_len = size;
	} else {
		/* copied/incompressible/zero/error: let zram store the page raw */
		req->dst_len = PAGE_SIZE;
	}
	complete(&req->done);
}

static int zcomp_eh_setup_params(struct zcomp_params *params)
{
	struct eh_device *eh_dev = eh_create(zcomp_eh_compress_done);

	if (IS_ERR(eh_dev))
		return PTR_ERR(eh_dev);

	params->drv_data = eh_dev;
	return 0;
}

static void zcomp_eh_release_params(struct zcomp_params *params)
{
	if (params->drv_data) {
		eh_destroy(params->drv_data);
		params->drv_data = NULL;
	}
}

static int zcomp_eh_create_ctx(struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	/* bounce page for buffers outside the linear map */
	ctx->context = alloc_page(GFP_KERNEL);
	return ctx->context ? 0 : -ENOMEM;
}

static void zcomp_eh_destroy_ctx(struct zcomp_ctx *ctx)
{
	if (ctx->context)
		__free_page(ctx->context);
	ctx->context = NULL;
}

static int zcomp_eh_compress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			     struct zcomp_req *req)
{
	struct zcomp_eh_req ereq = {
		.dst = req->dst,
		.dst_len = req->dst_len,
	};
	int ret;

	/* EH works on whole pages; zram always hands over a mapped page */
	if (req->src_len != PAGE_SIZE || offset_in_page(req->src) ||
	    !virt_addr_valid(req->src)) {
		req->dst_len = PAGE_SIZE;
		return 0;
	}

	init_completion(&ereq.done);
	ret = eh_compress_page(params->drv_data, virt_to_page(req->src), &ereq);
	if (ret)
		return ret;

	wait_for_completion(&ereq.done);
	req->dst_len = ereq.dst_len;
	return 0;
}

static int zcomp_eh_decompress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			       struct zcomp_req *req)
{
	struct page *bounce = ctx->context;
	void *src = (void *)req->src;
	int ret;

	if (req->dst_len != PAGE_SIZE || offset_in_page(req->dst) ||
	    req->src_len > PAGE_SIZE)
		return -EINVAL;

	/* compressed_writeback read: decompress into the bounce page */
	if (!virt_addr_valid(req->dst)) {
		if (!virt_addr_valid(src))
			return -EINVAL;
		ret = eh_decompress_page(params->drv_data, src, req->src_len, bounce);
		if (!ret)
			memcpy(req->dst, page_address(bounce), PAGE_SIZE);
		return ret;
	}

	/* EH bounces misaligned sources itself, but would use aligned ones in place */
	if (!virt_addr_valid(src)) {
		memcpy(page_address(bounce), src, req->src_len);
		src = page_address(bounce);
	}

	return eh_decompress_page(params->drv_data, src, req->src_len,
				  virt_to_page(req->dst));
}

static const struct zcomp_ops backend_lz77eh = {
	.compress	= zcomp_eh_compress,
	.decompress	= zcomp_eh_decompress,
	.create_ctx	= zcomp_eh_create_ctx,
	.destroy_ctx	= zcomp_eh_destroy_ctx,
	.setup_params	= zcomp_eh_setup_params,
	.release_params	= zcomp_eh_release_params,
	.name		= "lz77eh",
};

static int __init zcomp_eh_init(void)
{
	return zcomp_register_backend(&backend_lz77eh, THIS_MODULE);
}

static void __exit zcomp_eh_exit(void)
{
	zcomp_unregister_backend(&backend_lz77eh);
}

module_init(zcomp_eh_init);
module_exit(zcomp_eh_exit);
MODULE_DESCRIPTION("Emerald Hill (lz77eh) backend for GKI zram");
MODULE_LICENSE("GPL");
MODULE_SOFTDEP("pre: eh zram");
