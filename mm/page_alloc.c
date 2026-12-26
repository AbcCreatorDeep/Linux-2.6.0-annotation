/*
 *  linux/mm/page_alloc.c
 *
 *  Manages the free list, the system allocates free pages here.
 *  Note that kmalloc() lives in slab.c
 *
 *  Copyright (C) 1991, 1992, 1993, 1994  Linus Torvalds
 *  Swap reorganised 29.12.95, Stephen Tweedie
 *  Support of BIGMEM added by Gerhard Wichert, Siemens AG, July 1999
 *  Reshaped it to be a zoned allocator, Ingo Molnar, Red Hat, 1999
 *  Discontiguous memory support, Kanoj Sarcar, SGI, Nov 1999
 *  Zone balancing, Kanoj Sarcar, SGI, Jan 2000
 *  Per cpu hot/cold page lists, bulk allocation, Martin J. Bligh, Sept 2002
 *          (lots of bits borrowed from Ingo Molnar & Andrew Morton)
 */

#include <linux/config.h>
#include <linux/stddef.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/interrupt.h>
#include <linux/pagemap.h>
#include <linux/bootmem.h>
#include <linux/compiler.h>
#include <linux/module.h>
#include <linux/suspend.h>
#include <linux/pagevec.h>
#include <linux/blkdev.h>
#include <linux/slab.h>
#include <linux/notifier.h>
#include <linux/topology.h>
#include <linux/sysctl.h>
#include <linux/cpu.h>

#include <asm/tlbflush.h>

DECLARE_BITMAP(node_online_map, MAX_NUMNODES);
DECLARE_BITMAP(memblk_online_map, MAX_NR_MEMBLKS);
struct pglist_data *pgdat_list;
unsigned long totalram_pages;
unsigned long totalhigh_pages;
int nr_swap_pages;
int numnodes = 1;
int sysctl_lower_zone_protection = 0;

EXPORT_SYMBOL(totalram_pages);
EXPORT_SYMBOL(nr_swap_pages);

/*
 * Used by page_zone() to look up the address of the struct zone whose
 * id is encoded in the upper bits of page->flags
 */
struct zone *zone_table[MAX_NR_ZONES*MAX_NUMNODES];
EXPORT_SYMBOL(zone_table);

static char *zone_names[MAX_NR_ZONES] = { "DMA", "Normal", "HighMem" };
int min_free_kbytes = 1024; // 最低的 page 页的大小，单位是 KB

/*
 * Temporary debugging check for pages not lying within a given zone.
 */
static int bad_range(struct zone *zone, struct page *page)
{
	if (page_to_pfn(page) >= zone->zone_start_pfn + zone->spanned_pages)
		return 1;
	if (page_to_pfn(page) < zone->zone_start_pfn)
		return 1;
	if (zone != page_zone(page))
		return 1;
	return 0;
}

static void bad_page(const char *function, struct page *page)
{
	printk("Bad page state at %s\n", function);
	printk("flags:0x%08lx mapping:%p mapped:%d count:%d\n",
		page->flags, page->mapping,
		page_mapped(page), page_count(page));
	printk("Backtrace:\n");
	dump_stack();
	printk("Trying to fix it up, but a reboot is needed\n");
	page->flags &= ~(1 << PG_private	|
			1 << PG_locked	|
			1 << PG_lru	|
			1 << PG_active	|
			1 << PG_dirty	|
			1 << PG_writeback);
	set_page_count(page, 0);
	page->mapping = NULL;
}

#ifndef CONFIG_HUGETLB_PAGE
#define prep_compound_page(page, order) do { } while (0)
#define destroy_compound_page(page, order) do { } while (0)
#else
/*
 * Higher-order pages are called "compound pages".  They are structured thusly:
 *
 * The first PAGE_SIZE page is called the "head page".
 *
 * The remaining PAGE_SIZE pages are called "tail pages".
 *
 * All pages have PG_compound set.  All pages have their lru.next pointing at
 * the head page (even the head page has this).
 *
 * The head page's lru.prev, if non-zero, holds the address of the compound
 * page's put_page() function.
 *
 * The order of the allocation is stored in the first tail page's lru.prev.
 * This is only for debug at present.  This usage means that zero-order pages
 * may not be compound.
 */
static void prep_compound_page(struct page *page, unsigned long order)
{
	int i;
	int nr_pages = 1 << order;

	page->lru.prev = NULL;
	page[1].lru.prev = (void *)order;
	for (i = 0; i < nr_pages; i++) {
		struct page *p = page + i;

		SetPageCompound(p);
		p->lru.next = (void *)page;
	}
}

static void destroy_compound_page(struct page *page, unsigned long order)
{
	int i;
	int nr_pages = 1 << order;

	if (page[1].lru.prev != (void *)order)
		bad_page(__FUNCTION__, page);

	for (i = 0; i < nr_pages; i++) {
		struct page *p = page + i;

		if (!PageCompound(p))
			bad_page(__FUNCTION__, page);
		if (p->lru.next != (void *)page)
			bad_page(__FUNCTION__, page);
		ClearPageCompound(p);
	}
}
#endif		/* CONFIG_HUGETLB_PAGE */

/*
 * Freeing function for a buddy system allocator.
 *
 * The concept of a buddy system is to maintain direct-mapped table
 * (containing bit values) for memory blocks of various "orders".
 * The bottom level table contains the map for the smallest allocatable
 * units of memory (here, pages), and each level above it describes
 * pairs of units from the levels below, hence, "buddies".
 * 
 * At a high level, all that happens here is marking the table entry
 * at the bottom level available, and propagating the changes upward
 * as necessary, plus some accounting needed to play nicely with other
 * parts of the VM system.
 * 
 * At each level, we keep one bit for each pair of blocks, which
 * is set to 1 iff only one of the pair is allocated.  So when we
 * are allocating or freeing one, we can derive the state of the
 * other.  That is, if we allocate a small block, and both were   
 * free, the remainder of the region must be split into blocks.   
 * If a block is freed, and its buddy is also free, then this
 * triggers coalescing into a block of larger size.            
 *
 * -- wli
 */

static inline void __free_pages_bulk (struct page *page, struct page *base,
		struct zone *zone, struct free_area *area, unsigned long mask,
		unsigned int order)
{
	unsigned long page_idx, index;

	// 由于当前我们只看 释放 2^0 的页，所以 mask = 0xFFFFFFFFFFFFFFFF << 0 = 0xFFFFFFFFFFFFFFFF
	if (order) // 如果 0rder 不为空，表示 2^order 个页是连续的，构成一个 compound page ，所以需要销毁 compound page
		// 如何表示一个页 是一个 连续物理内存页中的一部分？page->flags 中放入 PG_compound 标志位
		destroy_compound_page(page, order);

	// 当前释放的页 距离当前 zone 的起始页的偏移量 （ page 地址 - base 的地址）C 语言中，两个同类型的指针相减，得到的是它们之间的元素个数，而不是字节数
	page_idx = page - base; 

	/**
	 * 可见这里以 低位 为对齐标准，因为 每一层的伙伴的 index 不一样，观察下 这些 起始 index 的末尾 都是 偶数，且按照对应 level 对齐
	 * 
	 * 0 层：没有伙伴
	 * 1 层： 0，2（10），4，6，8
	 * 2 层： 0，4（100），8，12
	 * 3 层： 0，8（1000），16，24
	 * 4 层： 0，16（10000），32，48
	 * 
	 * order = 0 mask = 0xFFFFFFFFFFFFFFFF << 0 = 0xFFFFFFFFFFFFFFFF（1111）~mask = 0x0000000000000000（0000）
	 * order = 1 mask = 0xFFFFFFFFFFFFFFFF << 1 = 0xFFFFFFFFFFFFFFFE（1110）~mask = 0x0000000000000001（0001）
	 * order = 2 mask = 0xFFFFFFFFFFFFFFFF << 2 = 0xFFFFFFFFFFFFFFFC（1100）~mask = 0x0000000000000003（0011）
	 * order = 3 mask = 0xFFFFFFFFFFFFFFFF << 3 = 0xFFFFFFFFFFFFFFF8（1000）~mask = 0x0000000000000007（0111）
	 * order = 4 mask = 0xFFFFFFFFFFFFFFFF << 4 = 0xFFFFFFFFFFFFFFF0（0000）~mask = 0x000000000000000F（1111）
	 */
	if (page_idx & ~mask)
		BUG();
	
	// 每个 free_area 结构体中，map 位图中每一位表示 2^order 个页的状态，1 表示 已经分配，0 表示 空闲
	// 注意：当前我们研究的上下文是：初始化的上下文，也即 里面是：zone->free_area[i].map = 
	//		  (unsigned long *) alloc_bootmem_node(pgdat, bitmap_size); 默认为 0

	// 这里使用 高位 来定位 当前页 所在的 位图的索引下标（详细请看图解）
	index = page_idx >> (1 + order);
	// 0x0 - 0xFFFFFFFFFFFFFFFF  
	zone->free_pages -= mask; // 空闲页的数据量递增 : 无符号数的 减法 0 - 0xFFFFFFFFFFFFFFFF + 2^64 = 1 ,无符号数的 减法 1 - 0xFFFFFFFFFFFFFFFF + 2^64 = 2

	while (mask + (1 << (MAX_ORDER-1))) { // 遍历从 2^0 -> 2^10
		struct page *buddy1, *buddy2;

		BUG_ON(area >= zone->free_area + MAX_ORDER);
		/**
		 *  若当前 area->map[index] 位图 是 0 ，那么此时执行完该方法：返回 0 ， 0 变为 1
		 *  若当前 area->map[index] 位图 是 1 ，那么此时执行完该方法：返回 1 ， 1 变为 0
		 *  若当前 归还的是 0 阶 0 索引下标的页，由于初始化时，位图都是 0 ，所以，此时： 返回 0 ，同时  0 -> 1，所以 该 0 下标的页放入 0阶 free_list 链表中 
		 *  若当前 归还的是 0 阶 1 索引下标的页，由于上面已经将 0 阶的位图设置为 1 ，所以，此时： 返回 1 ，同时  1 -> 0 ，所以 该 1 下标的页 继续 下面的 buddy 1  的计算
		 *  向上遍历，找到 对应阶 的 伙伴页是 空闲的， 然后插入对应阶的 空闲链表，而由于 此时 1 阶没有空闲页，所以 这里将 0 阶的 0 下标的页 和 0 阶的 1 下标的页 
		 *  合并为 1 阶的 0 下标的页，插入到 1 阶的 free_list 链表中
		 **/
		if (!__test_and_change_bit(index, area->map))
			/*
			 * the buddy page is still allocated.
			 */
			break;
		/*
		 * Move the buddy up one level.
		 * This code is taking advantage of the identity:
		 * 	-mask = 1+~mask
		 * 此时 mask = 0xFFFFFFFFFFFFFFFF ，-mask = 0x0000000000000001（001）第 O 阶
		 * 
		 * 若 page_idx ： 0 ，那么 buddy1 = (000 ^ 001) = 1，buddy2 = 0
		 * 若 page_idx ： 1 ，那么 buddy1 = (001 ^ 001) = 0，buddy2 = 1
		 * 
		 * 若 page_idx ： 2 ，那么 buddy1 = (010 ^ 001) = 3，buddy2 = 2
		 * 若 page_idx ： 3 ，那么 buddy1 = (011 ^ 001) = 2，buddy2 = 3
		 * 
		 * 若 page_idx ： 4 ，那么 buddy1 = (100 ^ 001) = 5，buddy2 = 4
		 * 若 page_idx ： 5 ，那么 buddy1 = (101 ^ 001) = 4，buddy2 = 5
		 * 
		 * 此时 mask = 0xFFFFFFFFFFFFFFFE，那么 -mask = 0x0000000000000002（010）第 1 阶
		 * 
		 * 若 page_idx ： 0 ，那么 buddy1 = (000 ^ 010) = 2，buddy2 = 0
		 * 若 page_idx ： 2 ，那么 buddy1 = (010 ^ 010) = 0，buddy2 = 2
		 * 
		 * 若 page_idx ： 4 ，那么 buddy1 = (100 ^ 010) = 6，buddy2 = 4
		 * 若 page_idx ： 6 ，那么 buddy1 = (110 ^ 010) = 4，buddy2 = 6
		 * 
		 * 
		 */

		// 只要认定 另外一个 伙伴 是空闲的，那么就将他们合并
		buddy1 = base + (page_idx ^ -mask);
		buddy2 = base + page_idx;

		BUG_ON(bad_range(zone, buddy1));
		BUG_ON(bad_range(zone, buddy2));

		list_del(&buddy1->list); // 先将伙伴页从 当前 阶 中移除
		mask <<= 1; //  mask = 0xFFFFFFFFFFFFFFFF << 1 = 0xFFFFFFFFFFFFFFFE（1110）~mask = 0x0000000000000001（0001）
		area++; // 指针每次 ++ 等价于： area = area + sizeof(struct free_area) ，也即指向下一个阶的 free_area 结构体
		index >>= 1;
		page_idx &= mask;
	}

	list_add(&(base + page_idx)->list, &area->free_list); //  最后将合并的伙伴页 添加到所属的 order 的 free_list 链表中
}

static inline void free_pages_check(const char *function, struct page *page)
{
	if (	page_mapped(page) ||
		page->mapping != NULL ||
		page_count(page) != 0 ||
		(page->flags & (
			1 << PG_lru	|
			1 << PG_private |
			1 << PG_locked	|
			1 << PG_active	|
			1 << PG_reclaim	|
			1 << PG_slab	|
			1 << PG_writeback )))
		bad_page(function, page);
	if (PageDirty(page))
		ClearPageDirty(page);
}

/*
 * Frees a list of pages. 
 * Assumes all pages on list are in same zone, and of same order.
 * count is the number of pages to free, or 0 for all on the list.
 *
 * If the zone was previously in an "all pages pinned" state then look to
 * see if this freeing clears that state.
 *
 * And clear the zone's pages_scanned counter, to hold off the "all pages are
 * pinned" detection logic.
 */
static int
free_pages_bulk(struct zone *zone, int count,
		struct list_head *list, unsigned int order)
{
	unsigned long mask, flags;
	struct free_area *area;
	struct page *base, *page = NULL;
	int ret = 0;
	/**
	 * 易错点： 这里不是 16进制  左移，而是 二进制移位，我写为 16进制，是为了方便看和书写
	 * ~0: FFFF FFFF FFFF FFFF
	 * mask 0: FFFF FFFF FFFF FFFF
	 * mask 1: FFFF FFFF FFFF FFFF(1111) << 1 = FFFF FFFF FFFF FFFE(1110)
	 * mask 2: FFFF FFFF FFFF FFFF(1111) << 2 = FFFF FFFF FFFF FFFC(1100)
	 * mask 3: FFFF FFFF FFFF FFFF(1111) << 3 = FFFF FFFF FFFF FFF8(1000)
	 * mask 4: FFFF FFFF FFFF FFFF(1111) << 4 = FFFF FFFF FFFF FFF0(0000)
	 * mask 5: FFFF FFFF FFFF FFFF(1111) << 5 = FFFF FFFF FFFF FFE0(0000)
	 * mask 6: FFFF FFFF FFFF FFFF(1111) << 6 = FFFF FFFF FFFF FFC0(0000)
	 *  */ 
	mask = (~0UL) << order;	// order 总共是：0 - 10 ( MAR_ORDER = 11 )，每一级 都是 2 的 order 次方 个页的数量
	base = zone->zone_mem_map; // 当前 zone 的起始页帧结构：DMA 0M 的那个页的结构地址，Normal 16M 的那个页的结构地址
	area = zone->free_area + order; // 当前要释放 到 对应 的 伙伴算法的 2^order 的 free_area 结构体中
	spin_lock_irqsave(&zone->lock, flags);
	zone->all_unreclaimable = 0;
	zone->pages_scanned = 0;
	while (!list_empty(list) && count--) {  // 释放 count 个页，或者 list 中的所有页
		page = list_entry(list->prev, struct page, list);
		/* have to delete it as __free_pages_bulk list manipulates */
		list_del(&page->list); 
		__free_pages_bulk(page, base, zone, area, mask, order);
		ret++;
	}
	spin_unlock_irqrestore(&zone->lock, flags);
	return ret;
}

void __free_pages_ok(struct page *page, unsigned int order)
{
	LIST_HEAD(list);

	mod_page_state(pgfree, 1 << order);
	free_pages_check(__FUNCTION__, page);
	list_add(&page->list, &list);
	kernel_map_pages(page, 1<<order, 0);
	free_pages_bulk(page_zone(page), 1, &list, order);
}

#define MARK_USED(index, order, area) \
	__change_bit((index) >> (1+(order)), (area)->map)

static inline struct page *
expand(struct zone *zone, struct page *page,
	 unsigned long index, int low, int high, struct free_area *area)
{
	unsigned long size = 1 << high;

	while (high > low) {
		BUG_ON(bad_range(zone, page));
		area--;
		high--;
		size >>= 1;
		list_add(&page->list, &area->free_list);
		MARK_USED(index, high, area);
		index += size;
		page += size;
	}
	return page;
}

static inline void set_page_refs(struct page *page, int order)
{
#ifdef CONFIG_MMU
	set_page_count(page, 1);
#else
	int i;

	/*
	 * We need to reference all the pages for this order, otherwise if
	 * anyone accesses one of the pages with (get/put) it will be freed.
	 */
	for (i = 0; i < (1 << order); i++)
		set_page_count(page+i, 1);
#endif /* CONFIG_MMU */
}

/*
 * This page is about to be returned from the page allocator
 */
static void prep_new_page(struct page *page, int order)
{
	if (page->mapping || page_mapped(page) ||
	    (page->flags & (
			1 << PG_private	|
			1 << PG_locked	|
			1 << PG_lru	|
			1 << PG_active	|
			1 << PG_dirty	|
			1 << PG_reclaim	|
			1 << PG_writeback )))
		bad_page(__FUNCTION__, page);

	page->flags &= ~(1 << PG_uptodate | 1 << PG_error |
			1 << PG_referenced | 1 << PG_arch_1 |
			1 << PG_checked | 1 << PG_mappedtodisk);
	page->private = 0;
	set_page_refs(page, order);
}

/* 
 * Do the hard work of removing an element from the buddy allocator.
 * Call me with the zone->lock already held.
 */
static struct page *__rmqueue(struct zone *zone, unsigned int order)
{
	struct free_area * area;
	unsigned int current_order;
	struct page *page;
	unsigned int index;

	for (current_order = order; current_order < MAX_ORDER; ++current_order) {
		area = zone->free_area + current_order;
		if (list_empty(&area->free_list))
			continue;

		page = list_entry(area->free_list.next, struct page, list);
		list_del(&page->list);
		index = page - zone->zone_mem_map;
		if (current_order != MAX_ORDER-1)
			MARK_USED(index, current_order, area);
		zone->free_pages -= 1UL << order;
		return expand(zone, page, index, order, current_order, area);
	}

	return NULL;
}

/* 
 * Obtain a specified number of elements from the buddy allocator, all under
 * a single hold of the lock, for efficiency.  Add them to the supplied list.
 * Returns the number of new pages which were placed at *list.
 */
static int rmqueue_bulk(struct zone *zone, unsigned int order, 
			unsigned long count, struct list_head *list)
{
	unsigned long flags;
	int i;
	int allocated = 0;
	struct page *page;
	
	spin_lock_irqsave(&zone->lock, flags);
	for (i = 0; i < count; ++i) {
		page = __rmqueue(zone, order);
		if (page == NULL)
			break;
		allocated++;
		list_add_tail(&page->list, list);
	}
	spin_unlock_irqrestore(&zone->lock, flags);
	return allocated;
}

#ifdef CONFIG_PM
int is_head_of_free_region(struct page *page)
{
        struct zone *zone = page_zone(page);
        unsigned long flags;
	int order;
	struct list_head *curr;

	/*
	 * Should not matter as we need quiescent system for
	 * suspend anyway, but...
	 */
	spin_lock_irqsave(&zone->lock, flags);
	for (order = MAX_ORDER - 1; order >= 0; --order)
		list_for_each(curr, &zone->free_area[order].free_list)
			if (page == list_entry(curr, struct page, list)) {
				spin_unlock_irqrestore(&zone->lock, flags);
				return 1 << order;
			}
	spin_unlock_irqrestore(&zone->lock, flags);
        return 0;
}

/*
 * Spill all of this CPU's per-cpu pages back into the buddy allocator.
 */
void drain_local_pages(void)
{
	unsigned long flags;
	struct zone *zone;
	int i;

	local_irq_save(flags);	
	for_each_zone(zone) {
		struct per_cpu_pageset *pset;

		pset = &zone->pageset[smp_processor_id()];
		for (i = 0; i < ARRAY_SIZE(pset->pcp); i++) {
			struct per_cpu_pages *pcp;

			pcp = &pset->pcp[i];
			pcp->count -= free_pages_bulk(zone, pcp->count,
						&pcp->list, 0);
		}
	}
	local_irq_restore(flags);	
}
#endif /* CONFIG_PM */

/*
 * Free a 0-order page
 */
static void FASTCALL(free_hot_cold_page(struct page *page, int cold));

// 通用函数： cold 页是指 访问频率低的页（冷页）， hot 页是指 访问频率高的页（热页）
static void free_hot_cold_page(struct page *page, int cold)
{
	struct zone *zone = page_zone(page);
	struct per_cpu_pages *pcp;
	unsigned long flags;

	kernel_map_pages(page, 1, 0);
	inc_page_state(pgfree);
	free_pages_check(__FUNCTION__, page);
	// 取当前 CPU 的 热页的缓存
	pcp = &zone->pageset[get_cpu()].pcp[cold];
	local_irq_save(flags);

	// 超出 high 水位线，直接释放到 buddy 算法
	if (pcp->count >= pcp->high)
		// batch 表示两个意义： 1、每次释放的页的数量 2、每次从伙伴系统中获取的页的数量
		pcp->count -= free_pages_bulk(zone, pcp->batch, &pcp->list, 0);

	//  没超high 就直接挂链表
	list_add(&page->list, &pcp->list);
	pcp->count++;
	local_irq_restore(flags);
	put_cpu();
}

void free_hot_page(struct page *page)
{
	free_hot_cold_page(page, 0);
}
	
void free_cold_page(struct page *page)
{
	free_hot_cold_page(page, 1);
}

/*
 * Really, prep_compound_page() should be called from __rmqueue_bulk().  But
 * we cheat by calling it from here, in the order > 0 path.  Saves a branch
 * or two.
 */

static struct page *buffered_rmqueue(struct zone *zone, int order, int cold)
{
	unsigned long flags;
	struct page *page = NULL;

	if (order == 0) {
		struct per_cpu_pages *pcp;

		pcp = &zone->pageset[get_cpu()].pcp[cold];
		local_irq_save(flags);
		if (pcp->count <= pcp->low)
			pcp->count += rmqueue_bulk(zone, 0,
						pcp->batch, &pcp->list);
		if (pcp->count) {
			page = list_entry(pcp->list.next, struct page, list);
			list_del(&page->list);
			pcp->count--;
		}
		local_irq_restore(flags);
		put_cpu();
	}

	if (page == NULL) {
		spin_lock_irqsave(&zone->lock, flags);
		page = __rmqueue(zone, order);
		spin_unlock_irqrestore(&zone->lock, flags);
		if (order && page)
			prep_compound_page(page, order);
	}

	if (page != NULL) {
		BUG_ON(bad_range(zone, page));
		mod_page_state(pgalloc, 1 << order);
		prep_new_page(page, order);
	}
	return page;
}

/*
 * This is the 'heart' of the zoned buddy allocator.
 *
 * Herein lies the mysterious "incremental min".  That's the
 *
 *	local_low = z->pages_low;
 *	min += local_low;
 *
 * thing.  The intent here is to provide additional protection to low zones for
 * allocation requests which _could_ use higher zones.  So a GFP_HIGHMEM
 * request is not allowed to dip as deeply into the normal zone as a GFP_KERNEL
 * request.  This preserves additional space in those lower zones for requests
 * which really do need memory from those zones.  It means that on a decent
 * sized machine, GFP_HIGHMEM and GFP_KERNEL requests basically leave the DMA
 * zone untouched.
 */

/**
 * 
 * 直接向 伙伴算法分配页 的 通用函数，这里的分配单位 只能是页.
 * 考虑一个问题：分配内存时，如果内存不足了， 是不是会涉及到 回收问题，自己考虑一下 如何回收？
 * 伙伴算法中的页的去向有哪些：
 * address_space（基数树）
 * 1、mmap 不带 fd 的 匿名页（mmap -> mm_struct -> vma -> do_pagefault->alloc_page -> 填写 PTE 页表）
 * 2、mmap  带 fd 的 文件页 （mmap -> mm_struct -> vma -> do_pagefault->alloc_page -> 填写 PTE 页表）
 * 3、slab 
 * 4、write 和 read 函数的 page cache 和 基于 page cache 构建的 buffer cache
 * 
 * 如果是 进程的 文件页：
 * 1、如果是文件页 是干净的（没有被修改），那么直接释放
 * 2、如果是文件页 不干净的（被修改过），那么先调用 FS 将脏页写出 ，然后 再释放
 * 3、如果是匿名页 那么，如何释放？能不能释放？swap 分区
 * 
 * 所以，在linux 的内存管理机制中，除了必须了解 伙伴算法 和 slub slab 的原理以外，还需要重点了解内存回收机制，这是重点
 * */
struct page *
__alloc_pages(unsigned int gfp_mask, unsigned int order,
		struct zonelist *zonelist)
{

	// 如果涉及到回收，那么 必定会导致 当前分配任务的进程 阻塞，那么请问，有些场景 能不能阻塞？比如 中断上下文？
	const int wait = gfp_mask & __GFP_WAIT;
	unsigned long min;
	struct zone **zones, *classzone;
	struct page *page;
	struct reclaim_state reclaim_state;
	struct task_struct *p = current;
	int i;
	int cold;
	int do_retry;

	// 自旋锁 能不能睡眠
	might_sleep_if(wait);

	cold = 0; // 冷热页的概念
	if (gfp_mask & __GFP_COLD)
		cold = 1;

	// 只需要分析：NORMAL->DMA
	zones = zonelist->zones;  /* the list of zones suitable for gfp_mask */
	classzone = zones[0];  // 记录优先分配的 zone
	if (classzone == NULL)    /* no zones in the zonelist */
		return NULL;


	/* Go through the zonelist once, looking for a zone with enough free */
	min = 1UL << order;

	for (i = 0; zones[i] != NULL; i++) {
		struct zone *z = zones[i];
		unsigned long local_low;

		/*
		 * This is the fabled 'incremental min'. We let real-time tasks
		 * dip their real-time paws a little deeper into reserves.
		 */
		local_low = z->pages_low;

		// realtime task

		// 实时任务需要将 low 减半？实时任务优先级比较高，为了避免走 该循环结束后的  
		// 低于 low 的 回收动作，那么 主动放宽  low 水位线，使得 实时任务可以立即分配到内存
		if (rt_task(p)) 
			local_low >>= 1;

		min += local_low;

		if (z->free_pages >= min || // 如果分配完  1UL << order 个页后，内存不会低于 Low
				// 空闲内存较多，但是由于进程的上下文比较紧急，尽管分配大量内存后，可用内存低于水位线，也允许 分配
				(!wait && z->free_pages >= z->pages_high)) { 
			/**
			 *  正常分配的代码：直接进入 zone的 freelist 里面去分配，分配逻辑：
			 * 1、直接找到 order 所在的 freelist 链表，直接分配（头部直接取）
			 * 2、若 order 所在的 freelist 链表 为空，那么 向 order + 1 上尝试分配 
			 * 3、一直循环直到 MAX_ORDER - 1 找到后 拆分为两半向下  一直递归 到 要分配的 order 层级 ，
			 *    每经过一个层级 切割一般 留在 当前 order 处 
			 */
			page = buffered_rmqueue(z, order, cold);
			if (page)
		       		goto got_pg;
		}
		// 向更低一级的 zone （备用 zone）分配内存，在这里就是 DMA
		// 递增 需要 DMA  保留的页 的 个数，尽量不要 占用过多的 DMA  区域的 页，也就是：给 DMA 多留点页
		min += z->pages_low * 1;
	}

	// NORMAL 如果分配完内存后可用页低于 low，而且 DMA 也没额外的页可用了
	for (i = 0; zones[i] != NULL; i++)
		wakeup_kswapd(zones[i]); // 这里是重点 异步回收（已经讲完了）

	/* Go through the zonelist again, taking __GFP_HIGH into account */



	// 前一个循环使用 low 作为分配界定点，这里使用 min，再下沉一个等级
	// @todo	学生已晕，先打住
	min = 1UL << order;
	for (i = 0; zones[i] != NULL; i++) {
		unsigned long local_min;
		struct zone *z = zones[i];

		local_min = z->pages_min;
		if (gfp_mask & __GFP_HIGH)
			local_min >>= 2;
		if (rt_task(p))
			local_min >>= 1;
		min += local_min;
		if (z->free_pages >= min ||
				(!wait && z->free_pages >= z->pages_high)) {
			page = buffered_rmqueue(z, order, cold);
			if (page)
				goto got_pg;
		}
		min += local_min * sysctl_lower_zone_protection;
	}

	/* here we're in the low on memory slow path */

rebalance:
	if ((p->flags & (PF_MEMALLOC | PF_MEMDIE)) && !in_interrupt()) {
		/* go through the zonelist yet again, ignoring mins */
		for (i = 0; zones[i] != NULL; i++) {
			struct zone *z = zones[i];

			page = buffered_rmqueue(z, order, cold);
			if (page)
				goto got_pg;
		}
		goto nopage;
	}

	/* Atomic allocations - we can't balance anything */
	if (!wait)
		goto nopage;

	p->flags |= PF_MEMALLOC;
	reclaim_state.reclaimed_slab = 0;
	p->reclaim_state = &reclaim_state;

	try_to_free_pages(classzone, gfp_mask, order);

	p->reclaim_state = NULL;
	p->flags &= ~PF_MEMALLOC;

	/* go through the zonelist yet one more time */
	min = 1UL << order;
	for (i = 0; zones[i] != NULL; i++) {
		struct zone *z = zones[i];

		min += z->pages_min;
		if (z->free_pages >= min ||
				(!wait && z->free_pages >= z->pages_high)) {
			page = buffered_rmqueue(z, order, cold);
			if (page)
				goto got_pg;
		}
		min += z->pages_low * sysctl_lower_zone_protection;
	}

	/*
	 * Don't let big-order allocations loop unless the caller explicitly
	 * requests that.  Wait for some write requests to complete then retry.
	 *
	 * In this implementation, __GFP_REPEAT means __GFP_NOFAIL, but that
	 * may not be true in other implementations.
	 */
	do_retry = 0;
	if (!(gfp_mask & __GFP_NORETRY)) {
		if ((order <= 3) || (gfp_mask & __GFP_REPEAT))
			do_retry = 1;
		if (gfp_mask & __GFP_NOFAIL)
			do_retry = 1;
	}
	if (do_retry) {
		blk_congestion_wait(WRITE, HZ/50);
		goto rebalance;
	}

nopage:
	if (!(gfp_mask & __GFP_NOWARN)) {
		printk("%s: page allocation failure."
			" order:%d, mode:0x%x\n",
			p->comm, order, gfp_mask);
	}
	return NULL;
got_pg:
	kernel_map_pages(page, 1 << order, 1);
	return page;
}

EXPORT_SYMBOL(__alloc_pages);

/*
 * Common helper functions.
 */
unsigned long __get_free_pages(unsigned int gfp_mask, unsigned int order)
{
	struct page * page;
	// 从伙伴算法中 获 2^order 页
	page = alloc_pages(gfp_mask, order);
	if (!page)
		return 0;
	return (unsigned long) page_address(page); // 开启内核映射后，返回该页的虚拟地址： PAGE_OFFSET(0) + page->index * PAGE_SIZE
}

EXPORT_SYMBOL(__get_free_pages);

// 伙伴算法 分配页后，清零该页的内容。类比于：cmalloc
unsigned long get_zeroed_page(unsigned int gfp_mask)
{
	struct page * page;

	/*
	 * get_zeroed_page() returns a 32-bit address, which cannot represent
	 * a highmem page
	 */
	BUG_ON(gfp_mask & __GFP_HIGHMEM);

	page = alloc_pages(gfp_mask, 0);
	if (page) {
		void *address = page_address(page);
		clear_page(address);
		return (unsigned long) address;
	}
	return 0;
}

EXPORT_SYMBOL(get_zeroed_page);

void __pagevec_free(struct pagevec *pvec)
{
	int i = pagevec_count(pvec);

	while (--i >= 0) // 丢到 CPU 的 PCP
		free_hot_cold_page(pvec->pages[i], pvec->cold);
}


// 通用页释放算法： 将当前 page 页 还给  2^order 处的伙伴算法 
//1、 从 allocate_pages 分配的页，也可以通过该方法还给伙伴算法 2、在系统初始化时，也会利用该方法将 bootmem 的空闲页还给伙伴算法
void __free_pages(struct page *page, unsigned int order)
{
	if (!PageReserved(page) && put_page_testzero(page)) {
		if (order == 0)
			free_hot_page(page);
		else
			__free_pages_ok(page, order);
	}
}

EXPORT_SYMBOL(__free_pages);

void free_pages(unsigned long addr, unsigned int order)
{
	if (addr != 0) {
		BUG_ON(!virt_addr_valid(addr));
		__free_pages(virt_to_page(addr), order);
	}
}

EXPORT_SYMBOL(free_pages);

/*
 * Total amount of free (allocatable) RAM:
 */
unsigned int nr_free_pages(void)
{
	unsigned int sum = 0;
	struct zone *zone;

	for_each_zone(zone)
		sum += zone->free_pages;

	return sum;
}

EXPORT_SYMBOL(nr_free_pages);

unsigned int nr_used_zone_pages(void)
{
	unsigned int pages = 0;
	struct zone *zone;

	for_each_zone(zone)
		pages += zone->nr_active + zone->nr_inactive;

	return pages;
}

#ifdef CONFIG_NUMA
unsigned int nr_free_pages_pgdat(pg_data_t *pgdat)
{
	unsigned int i, sum = 0;

	for (i = 0; i < MAX_NR_ZONES; i++)
		sum += pgdat->node_zones[i].free_pages;

	return sum;
}
#endif

static unsigned int nr_free_zone_pages(int offset)
{
	pg_data_t *pgdat;
	unsigned int sum = 0;

	for_each_pgdat(pgdat) {
		struct zonelist *zonelist = pgdat->node_zonelists + offset;
		struct zone **zonep = zonelist->zones;
		struct zone *zone;

		for (zone = *zonep++; zone; zone = *zonep++) {
			unsigned long size = zone->present_pages;
			unsigned long high = zone->pages_high;
			if (size > high)
				sum += size - high;
		}
	}

	return sum;
}

/*
 * Amount of free RAM allocatable within ZONE_DMA and ZONE_NORMAL
 */
unsigned int nr_free_buffer_pages(void)
{
	return nr_free_zone_pages(GFP_USER & GFP_ZONEMASK);
}

/*
 * Amount of free RAM allocatable within all zones
 */
unsigned int nr_free_pagecache_pages(void)
{
	return nr_free_zone_pages(GFP_HIGHUSER & GFP_ZONEMASK);
}

#ifdef CONFIG_HIGHMEM
unsigned int nr_free_highpages (void)
{
	pg_data_t *pgdat;
	unsigned int pages = 0;

	for_each_pgdat(pgdat)
		pages += pgdat->node_zones[ZONE_HIGHMEM].free_pages;

	return pages;
}
#endif

#ifdef CONFIG_NUMA
static void show_node(struct zone *zone)
{
	printk("Node %d ", zone->zone_pgdat->node_id);
}
#else
#define show_node(zone)	do { } while (0)
#endif

/*
 * Accumulate the page_state information across all CPUs.
 * The result is unavoidably approximate - it can change
 * during and after execution of this function.
 */
DEFINE_PER_CPU(struct page_state, page_states) = {0};
EXPORT_PER_CPU_SYMBOL(page_states);

atomic_t nr_pagecache = ATOMIC_INIT(0);
EXPORT_SYMBOL(nr_pagecache);
#ifdef CONFIG_SMP
DEFINE_PER_CPU(long, nr_pagecache_local) = 0;
#endif

void __get_page_state(struct page_state *ret, int nr)
{
	int cpu = 0;

	memset(ret, 0, sizeof(*ret));
	while (cpu < NR_CPUS) {
		unsigned long *in, *out, off;

		if (!cpu_online(cpu)) {
			cpu++;
			continue;
		}

		in = (unsigned long *)&per_cpu(page_states, cpu);
		cpu++;
		if (cpu < NR_CPUS && cpu_online(cpu))
			prefetch(&per_cpu(page_states, cpu));
		out = (unsigned long *)ret;
		for (off = 0; off < nr; off++)
			*out++ += *in++;
	}
}

void get_page_state(struct page_state *ret)
{
	int nr;

	nr = offsetof(struct page_state, GET_PAGE_STATE_LAST);
	nr /= sizeof(unsigned long);

	__get_page_state(ret, nr + 1);
}

void get_full_page_state(struct page_state *ret)
{
	__get_page_state(ret, sizeof(*ret) / sizeof(unsigned long));
}

void get_zone_counts(unsigned long *active,
		unsigned long *inactive, unsigned long *free)
{
	struct zone *zone;

	*active = 0;
	*inactive = 0;
	*free = 0;
	for_each_zone(zone) {
		*active += zone->nr_active;
		*inactive += zone->nr_inactive;
		*free += zone->free_pages;
	}
}

void si_meminfo(struct sysinfo *val)
{
	val->totalram = totalram_pages;
	val->sharedram = 0;
	val->freeram = nr_free_pages();
	val->bufferram = nr_blockdev_pages();
#ifdef CONFIG_HIGHMEM
	val->totalhigh = totalhigh_pages;
	val->freehigh = nr_free_highpages();
#else
	val->totalhigh = 0;
	val->freehigh = 0;
#endif
	val->mem_unit = PAGE_SIZE;
}

EXPORT_SYMBOL(si_meminfo);

#ifdef CONFIG_NUMA
void si_meminfo_node(struct sysinfo *val, int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);

	val->totalram = pgdat->node_present_pages;
	val->freeram = nr_free_pages_pgdat(pgdat);
	val->totalhigh = pgdat->node_zones[ZONE_HIGHMEM].present_pages;
	val->freehigh = pgdat->node_zones[ZONE_HIGHMEM].free_pages;
	val->mem_unit = PAGE_SIZE;
}
#endif

#define K(x) ((x) << (PAGE_SHIFT-10))

/*
 * Show free area list (used inside shift_scroll-lock stuff)
 * We also calculate the percentage fragmentation. We do this by counting the
 * memory on each free list with the exception of the first item on the list.
 */
void show_free_areas(void)
{
	struct page_state ps;
	int cpu, temperature;
	unsigned long active;
	unsigned long inactive;
	unsigned long free;
	struct zone *zone;

	for_each_zone(zone) {
		show_node(zone);
		printk("%s per-cpu:", zone->name);

		if (!zone->present_pages) {
			printk(" empty\n");
			continue;
		} else
			printk("\n");

		for (cpu = 0; cpu < NR_CPUS; ++cpu) {
			struct per_cpu_pageset *pageset = zone->pageset + cpu;
			for (temperature = 0; temperature < 2; temperature++)
				printk("cpu %d %s: low %d, high %d, batch %d\n",
					cpu,
					temperature ? "cold" : "hot",
					pageset->pcp[temperature].low,
					pageset->pcp[temperature].high,
					pageset->pcp[temperature].batch);
		}
	}

	get_page_state(&ps);
	get_zone_counts(&active, &inactive, &free);

	printk("\nFree pages: %11ukB (%ukB HighMem)\n",
		K(nr_free_pages()),
		K(nr_free_highpages()));

	printk("Active:%lu inactive:%lu dirty:%lu writeback:%lu "
		"unstable:%lu free:%u\n",
		active,
		inactive,
		ps.nr_dirty,
		ps.nr_writeback,
		ps.nr_unstable,
		nr_free_pages());

	for_each_zone(zone) {
		show_node(zone);
		printk("%s"
			" free:%lukB"
			" min:%lukB"
			" low:%lukB"
			" high:%lukB"
			" active:%lukB"
			" inactive:%lukB"
			"\n",
			zone->name,
			K(zone->free_pages),
			K(zone->pages_min),
			K(zone->pages_low),
			K(zone->pages_high),
			K(zone->nr_active),
			K(zone->nr_inactive)
			);
	}

	for_each_zone(zone) {
		struct list_head *elem;
 		unsigned long nr, flags, order, total = 0;

		show_node(zone);
		printk("%s: ", zone->name);
		if (!zone->present_pages) {
			printk("empty\n");
			continue;
		}

		spin_lock_irqsave(&zone->lock, flags);
		for (order = 0; order < MAX_ORDER; order++) {
			nr = 0;
			list_for_each(elem, &zone->free_area[order].free_list)
				++nr;
			total += nr << order;
			printk("%lu*%lukB ", nr, K(1UL) << order);
		}
		spin_unlock_irqrestore(&zone->lock, flags);
		printk("= %lukB\n", K(total));
	}

	show_swap_cache_info();
}

/*
 * Builds allocation fallback zone lists.

 */
static int __init build_zonelists_node(pg_data_t *pgdat, struct zonelist *zonelist, int j, int k)
{	

	// 第一次循环：j 为 0 ，k 等于 NORMAL: 此时 返回 2 ，zonelist：ZONE_NORMAL -> ZONE_DMA
	// 第一次循环：j 为 0 ，k 等于 DMA: 此时 返回 1 ，zonelist: ZONE_DMA
	// 不要陷入思维误区： 这里 的 case 没有 break
	switch (k) {
		struct zone *zone;
	default:
		BUG();
	case ZONE_HIGHMEM:
		zone = pgdat->node_zones + ZONE_HIGHMEM;
		if (zone->present_pages) {
#ifndef CONFIG_HIGHMEM
			BUG();
#endif
			zonelist->zones[j++] = zone;
		}
		// no break；
	case ZONE_NORMAL:
		zone = pgdat->node_zones + ZONE_NORMAL;
		if (zone->present_pages)
			zonelist->zones[j++] = zone; // zonelist->zones[0] = ZONE_NORMAL
		// no break；
	case ZONE_DMA:
		zone = pgdat->node_zones + ZONE_DMA;
		if (zone->present_pages)
			zonelist->zones[j++] = zone; // zonelist->zones[1] = ZONE_DMA
		// no break；
	}

	return j;
}



/**
 * 内核初始化时，得到 pg_data_t ，然后 排布 其中 的 zone 的分配顺序到 zone list 中
 * 考虑： pg_data_t 在哪构建的？内核 如何 得知当前 物理内存有多大，有多少个？
 * PCIE 初始化时，如何让 内核 得到当前 系统中存在的 PCIE 设备？BIOS -> ACPI 配置表中
 */
static void __init build_zonelists(pg_data_t *pgdat)
{
	int i, j, k, node, local_node;

	local_node = pgdat->node_id;//  SMP 这里为 0
	printk("Building zonelist for node : %d\n", local_node);

	/*
	zone list 的作用： 根据要分配的区域，构建分配兼容数组，策略自己定义：
	如果是 SMP 那就很简单：NORMAL->DMA、DMA
	如果是 NUMA 那就两种策略：
	1、优先分配 本地NODE 的内存：NORMAL（NODE0）->DMA（NODE0）->NORMAL（NODE1）->DMA（NODE1）
	2、优先分配 整个 系统物理 内存：NORMAL（NODE0）->NORMAL（NODE1）->DMA（NODE0）->DMA（NODE1）
	如果是 高版本，存在： DMA 、DMA32、NORMAL 情况如上
	 */ 
	for (i = 0; i < MAX_NR_ZONES; i++) {
		struct zonelist *zonelist;

		// 第一次循环这里构建的是 NORMAL 的 zonelist
		// 第一次循环这里构建的是 DMA 的 zonelist
		zonelist = pgdat->node_zonelists + i;
		memset(zonelist, 0, sizeof(*zonelist));

		j = 0;
		k = ZONE_NORMAL;

		if (i & __GFP_HIGHMEM)
			k = ZONE_HIGHMEM;
		if (i & __GFP_DMA) // __GFP_DMA	0x01
			k = ZONE_DMA;
		// 返回 1
 		j = build_zonelists_node(pgdat, zonelist, j, k);
 		/*
 		 * Now we build the zonelist so that it contains the zones
 		 * of all the other nodes.
 		 * We don't want to pressure a particular node, so when
 		 * building the zones for node N, we make sure that the
 		 * zones coming right after the local ones are those from
 		 * node N+1 (modulo N)
 		 */
		
		// numa 架构执行，SMP 不执行以下两个 for 循环
 		for (node = local_node + 1; node < numnodes; node++)
 			j = build_zonelists_node(NODE_DATA(node), zonelist, j, k);

 		for (node = 0; node < local_node; node++)
 			j = build_zonelists_node(NODE_DATA(node), zonelist, j, k);
 
		zonelist->zones[j++] = NULL;
	} 
}

// 在这里需要了解到：只有两个 ZONE（DMA、NORMAL） ，且 是 SMP 架构，不是 NUMA 所以情况就很简单
void __init build_all_zonelists(void)
{
	int i;

	for(i = 0 ; i < numnodes ; i++)
		build_zonelists(NODE_DATA(i));
}

/*
 * Helper functions to size the waitqueue hash table.
 * Essentially these want to choose hash table sizes sufficiently
 * large so that collisions trying to wait on pages are rare.
 * But in fact, the number of active page waitqueues on typical
 * systems is ridiculously low, less than 200. So this is even
 * conservative, even though it seems large.
 *
 * The constant PAGES_PER_WAITQUEUE specifies the ratio of pages to
 * waitqueues, i.e. the size of the waitq table given the number of pages.
 */
#define PAGES_PER_WAITQUEUE	256

static inline unsigned long wait_table_size(unsigned long pages)
{
	unsigned long size = 1;

	pages /= PAGES_PER_WAITQUEUE;

	while (size < pages)
		size <<= 1;

	/*
	 * Once we have dozens or even hundreds of threads sleeping
	 * on IO we've got bigger problems than wait queue collision.
	 * Limit the size of the wait table to a reasonable size.
	 */
	size = min(size, 4096UL);

	return max(size, 4UL);
}

/*
 * This is an integer logarithm so that shifts can be used later
 * to extract the more random high bits from the multiplicative
 * hash function before the remainder is taken.
 */
static inline unsigned long wait_table_bits(unsigned long size)
{
	return ffz(~size);
}

#define LONG_ALIGN(x) (((x)+(sizeof(long))-1)&~((sizeof(long))-1))

static void __init calculate_zone_totalpages(struct pglist_data *pgdat,
		unsigned long *zones_size, unsigned long *zholes_size)
{
	unsigned long realtotalpages, totalpages = 0;
	int i;

	// 计算当前系统中总共有多少个页
	for (i = 0; i < MAX_NR_ZONES; i++)
		totalpages += zones_size[i];

	// 该变量保存了当前 内存中总的 页数：8GB/4KB
	pgdat->node_spanned_pages = totalpages;
	realtotalpages = totalpages;
	if (zholes_size)
		for (i = 0; i < MAX_NR_ZONES; i++)
			realtotalpages -= zholes_size[i];
	// 该变量保存了当前 内存中当前 pgdata_t 管理的可用的页数
	// 但是由于 	zholes_size 是null，所以这里等价于 	 node_spanned_pages 8GB/4KB 个 
	pgdat->node_present_pages = realtotalpages;
	printk("On node %d totalpages: %lu\n", pgdat->node_id, realtotalpages);
}

/*
 * Get space for the valid bitmap.
 */
static void __init calculate_zone_bitmap(struct pglist_data *pgdat,
		unsigned long *zones_size)
{
	unsigned long size = 0;
	int i;

	for (i = 0; i < MAX_NR_ZONES; i++)
		size += zones_size[i];
	size = LONG_ALIGN((size + 7) >> 3);
	if (size) {
		pgdat->valid_addr_bitmap = 
			(unsigned long *)alloc_bootmem_node(pgdat, size);
		memset(pgdat->valid_addr_bitmap, 0, size);
	}
}

/*
 * Initially all pages are reserved - free ones are freed
 * up by free_all_bootmem() once the early boot process is
 * done. Non-atomic initialization, single-pass.
 */
void __init memmap_init_zone(struct page *start, unsigned long size, int nid,
		unsigned long zone, unsigned long start_pfn)
{
	struct page *page;
	// 前面分配了放 page 页的内存，这里开始初始化每一个 page 结构的变量
	for (page = start; page < (start + size); page++) {
		set_page_zone(page, nid * MAX_NR_ZONES + zone);
		set_page_count(page, 0); 
		SetPageReserved(page);
		INIT_LIST_HEAD(&page->list);
#ifdef WANT_PAGE_VIRTUAL
		/* The shift won't overflow because ZONE_NORMAL is below 4G. */
		if (zone != ZONE_HIGHMEM)
			set_page_address(page, __va(start_pfn << PAGE_SHIFT));
#endif
		start_pfn++;
	}
}

#ifndef __HAVE_ARCH_MEMMAP_INIT
#define memmap_init(start, size, nid, zone, start_pfn) \
	memmap_init_zone((start), (size), (nid), (zone), (start_pfn))
#endif

/*
 * Set up the zone data structures:
 *   - mark all pages reserved
 *   - mark all memory queues empty
 *   - clear the memory bitmaps
 */
static void __init free_area_init_core(struct pglist_data *pgdat,
		unsigned long *zones_size, unsigned long *zholes_size)
{
	unsigned long i, j;
	const unsigned long zone_required_alignment = 1UL << (MAX_ORDER-1);
	int cpu, nid = pgdat->node_id;
	struct page *lmem_map = pgdat->node_mem_map;
	unsigned long zone_start_pfn = pgdat->node_start_pfn;

	pgdat->nr_zones = 0;
	init_waitqueue_head(&pgdat->kswapd_wait);
	// 初始化：DMA 和 NORMAL zone 
	for (j = 0; j < MAX_NR_ZONES; j++) {
		struct zone *zone = pgdat->node_zones + j;
		unsigned long size, realsize;
		unsigned long batch;

		zone_table[nid * MAX_NR_ZONES + j] = zone;
		realsize = size = zones_size[j]; // 该 zone 的页数
		if (zholes_size)
			realsize -= zholes_size[j];

		// 该 zone 中 包含的可用页 和 总页数，在SMP 架构下，两者相同
		zone->spanned_pages = size;
		zone->present_pages = realsize;

		zone->name = zone_names[j];
		spin_lock_init(&zone->lock);
		spin_lock_init(&zone->lru_lock);

		zone->zone_pgdat = pgdat;
		zone->free_pages = 0;

		/*
		 * The per-cpu-pages pools are set to around 1000th of the
		 * size of the zone.  But no more than 1/4 of a meg - there's
		 * no point in going beyond the size of L2 cache.
		 *
		 * OK, so we don't know how big the cache is.  So guess.
		 */

		// 设计到 从 伙伴算法批量获取一段内存来给当前 CPU 分配，那么必然设计到：一次拿多少页？
		batch = zone->present_pages / 1024;
		if (batch * PAGE_SIZE > 256 * 1024) // 最多一次获取 256 KB的页
			batch = (256 * 1024) / PAGE_SIZE;

		batch /= 4;		/* We effectively *= 4 below */

		if (batch < 1) // 最小一个 
			batch = 1;

		// 根据CPU 的个数，初始化用于管理 这写 CPU 缓存的 伙伴算法中获取的页
		// CPU 中存在 TLB 和 L1 L2 L3 缓存，当一个页如果刚使用完就释放到 CPU 的缓存池中，那么属于 HOT 页，否则属于 COLD 页
		for (cpu = 0; cpu < NR_CPUS; cpu++) {
			struct per_cpu_pages *pcp;

			pcp = &zone->pageset[cpu].pcp[0];	/* hot */
			pcp->count = 0;

			// 热页 ： 性能要求高的场景使用，2 * batch 可以保证 仍然存在页可以给进程分配，6 * batch 可以保证缓存更多的页
			pcp->low = 2 * batch;
			pcp->high = 6 * batch;

			pcp->batch = 1 * batch;
			INIT_LIST_HEAD(&pcp->list);

			pcp = &zone->pageset[cpu].pcp[1];	/* cold */
			pcp->count = 0;

			// 冷页 ： 性能要求不高的场景使用，0 可以保证 伙伴算法中的页尽可能的给其他进程分配，
			// 2 * batch 缓存一定的页，尽可能将页返还给 伙伴算法，减轻 内存外碎片问题
			pcp->low = 0;
			pcp->high = 2 * batch;

			pcp->batch = 1 * batch;
			INIT_LIST_HEAD(&pcp->list);
		}

		printk("  %s zone: %lu pages, LIFO batch:%lu\n",
				zone_names[j], realsize, batch);

		INIT_LIST_HEAD(&zone->active_list);
		atomic_set(&zone->refill_counter, 0);
		INIT_LIST_HEAD(&zone->inactive_list);

		zone->nr_active = 0;
		zone->nr_inactive = 0;

		// 	unsigned long zones_size[MAX_NR_ZONES] = {0, 0, 0};
		if (!size) 
			continue;

		/*
		 * The per-page waitqueue mechanism uses hashed waitqueues
		 * per zone.
		 */
		// 进程 等待 的 hash 表（使用链地址法）
		zone->wait_table_size = wait_table_size(size);
		zone->wait_table_bits =
			wait_table_bits(zone->wait_table_size);
		zone->wait_table = (wait_queue_head_t *)
			alloc_bootmem_node(pgdat, zone->wait_table_size
						* sizeof(wait_queue_head_t));
			
		for(i = 0; i < zone->wait_table_size; ++i)
			init_waitqueue_head(zone->wait_table + i);
		
	    // 把不用的 HIGHMEM 也算在里面了，十分不合理
		pgdat->nr_zones = j+1;

		zone->zone_mem_map = lmem_map; // 当前zone 的起始页的 page 结构地址
		zone->zone_start_pfn = zone_start_pfn;// 当前 zone 的起始页帧号：DMA 0，NORMAL：16M的那个页的页帧号

		if ((zone_start_pfn) & (zone_required_alignment-1))
			printk("BUG: wrong zone alignment, it will crash\n");


	
		// 至此 ，所有 ZONE 中的页对应的元数据结构的 struct page 的属性填充完毕 
		memmap_init(lmem_map, size, nid, j, zone_start_pfn);

		zone_start_pfn += size;
		lmem_map += size;
		

		// 一切具备，只欠东风：0 ------- 10 的 空闲链表的头部还没有初始化
		for (i = 0; ; i++) {
			unsigned long bitmap_size;

			INIT_LIST_HEAD(&zone->free_area[i].free_list);
			if (i == MAX_ORDER-1) {
				// 最后一层 ，尽管两个物理内存连续，但是不能分配，所以最后一层没有伙伴
				zone->free_area[i].map = NULL;
				break;
			}

			/*
			 * Page buddy system uses "index >> (i+1)",
			 * where "index" is at most "size-1".
			 *
			 * The extra "+3" is to round down to byte
			 * size (8 bits per byte assumption). Thus
			 * we get "(size-1) >> (i+4)" as the last byte
			 * we can access.
			 *
			 * The "+1" is because we want to round the
			 * byte allocation up rather than down. So
			 * we should have had a "+7" before we shifted
			 * down by three. Also, we have to add one as
			 * we actually _use_ the last bit (it's [0,n]
			 * inclusive, not [0,n[).
			 *
			 * So we actually had +7+1 before we shift
			 * down by 3. But (n+8) >> 3 == (n >> 3) + 1
			 * (modulo overflows, which we do not have).
			 *
			 * Finally, we LONG_ALIGN because all bitmap
			 * operations are on longs.
			 */

			// 初始化位图，每位表示 两个 4kb 页，（size - 1 ) >> 1  = 需要多少个 bit 位
			// 需要多少个 bit 位 >> 3 = 需要多少个 8 byte
			// 所以写在一起： （size - 1 ) >> 4
			// 因为 伙伴算法 都是 从上一级 二分下来的，所以每上一级，伙伴减半 所以 
			// 最终得到：(size-1) >> (i+4)
			bitmap_size = (size-1) >> (i+4);
			bitmap_size = LONG_ALIGN(bitmap_size+1);
			zone->free_area[i].map = 
			  (unsigned long *) alloc_bootmem_node(pgdat, bitmap_size);
		}
	}
}

// smp 架构下：zholes_size 变量是 NULL ，因为不存在 内存空洞（NUMA 的 ，不是 MMIO 的）
void __init free_area_init_node(int nid, struct pglist_data *pgdat,
		struct page *node_mem_map, unsigned long *zones_size,
		unsigned long node_start_pfn, unsigned long *zholes_size)
{
	unsigned long size;

	pgdat->node_id = nid; // 0 不是 NUMA 
	pgdat->node_start_pfn = node_start_pfn; // 0 从第一个页帧开始
	calculate_zone_totalpages(pgdat, zones_size, zholes_size);
	if (!node_mem_map) { // 分配代表所有物理页 的 元数据结构： page 数组
		size = (pgdat->node_spanned_pages + 1) * sizeof(struct page);
		node_mem_map = alloc_bootmem_node(pgdat, size); // 算出总的字节数，那么使用 bootmem 分配器 分配 这段内存
		// 从 bootmem 的起始分配帧开始，从低内存向后找连续 size 对齐 到 4KB / 4KB 个 页帧，且 在bootmen 中 位为 0 的页帧
		// 将他们置 0 ，然后根据页帧号 把 起始的页帧转为 虚拟地址，返回给 node_mem_map
		// 举例，当前初始： 1111011111111000000000000000
		// 分配后：1111011111111 110000000000000
	}
	pgdat->node_mem_map = node_mem_map;

	// 初始化 zone 结构
	free_area_init_core(pgdat, zones_size, zholes_size);
	memblk_set_online(node_to_memblk(nid));

	calculate_zone_bitmap(pgdat, zones_size);
}

#ifndef CONFIG_DISCONTIGMEM
static bootmem_data_t contig_bootmem_data; // bootmem 位图分配器
struct pglist_data contig_page_data = { .bdata = &contig_bootmem_data };

EXPORT_SYMBOL(contig_page_data);


// 初始化 pglist_data 中的字段
void __init free_area_init(unsigned long *zones_size)
{
	// 之前说过：在NUMA 架构上，一个 package 就是一个 pgdata_t，而 这里 我们只讲 SMP ，所以只有个 pgdata_t，所以这里直接写死 
	// 0，从而复用 numa 初始化代码
	free_area_init_node(0, &contig_page_data, NULL, zones_size,
			__pa(PAGE_OFFSET) >> PAGE_SHIFT, NULL);
	// 以 8gb 为例，总共：2,097,152 个 page 页，所以这个数组的大小 为 ： 2,097,152 * sizeof（struct page）
	// 所以 struct page 结构的大小如果太大，将会 消耗更多的物理内存，导致 用户物理内存减少
	mem_map = contig_page_data.node_mem_map;
}
#endif

#ifdef CONFIG_PROC_FS

#include <linux/seq_file.h>

static void *frag_start(struct seq_file *m, loff_t *pos)
{
	pg_data_t *pgdat;
	loff_t node = *pos;

	for (pgdat = pgdat_list; pgdat && node; pgdat = pgdat->pgdat_next)
		--node;

	return pgdat;
}

static void *frag_next(struct seq_file *m, void *arg, loff_t *pos)
{
	pg_data_t *pgdat = (pg_data_t *)arg;

	(*pos)++;
	return pgdat->pgdat_next;
}

static void frag_stop(struct seq_file *m, void *arg)
{
}

/* 
 * This walks the freelist for each zone. Whilst this is slow, I'd rather 
 * be slow here than slow down the fast path by keeping stats - mjbligh
 */
static int frag_show(struct seq_file *m, void *arg)
{
	pg_data_t *pgdat = (pg_data_t *)arg;
	struct zone *zone;
	struct zone *node_zones = pgdat->node_zones;
	unsigned long flags;
	int order;

	for (zone = node_zones; zone - node_zones < MAX_NR_ZONES; ++zone) {
		if (!zone->present_pages)
			continue;

		spin_lock_irqsave(&zone->lock, flags);
		seq_printf(m, "Node %d, zone %8s ", pgdat->node_id, zone->name);
		for (order = 0; order < MAX_ORDER; ++order) {
			unsigned long nr_bufs = 0;
			struct list_head *elem;

			list_for_each(elem, &(zone->free_area[order].free_list))
				++nr_bufs;
			seq_printf(m, "%6lu ", nr_bufs);
		}
		spin_unlock_irqrestore(&zone->lock, flags);
		seq_putc(m, '\n');
	}
	return 0;
}

struct seq_operations fragmentation_op = {
	.start	= frag_start,
	.next	= frag_next,
	.stop	= frag_stop,
	.show	= frag_show,
};

static char *vmstat_text[] = {
	"nr_dirty",
	"nr_writeback",
	"nr_unstable",
	"nr_page_table_pages",
	"nr_mapped",
	"nr_slab",

	"pgpgin",
	"pgpgout",
	"pswpin",
	"pswpout",
	"pgalloc",

	"pgfree",
	"pgactivate",
	"pgdeactivate",
	"pgfault",
	"pgmajfault",

	"pgscan",
	"pgrefill",
	"pgsteal",
	"pginodesteal",
	"kswapd_steal",

	"kswapd_inodesteal",
	"pageoutrun",
	"allocstall",
	"pgrotated",
};

static void *vmstat_start(struct seq_file *m, loff_t *pos)
{
	struct page_state *ps;

	if (*pos >= ARRAY_SIZE(vmstat_text))
		return NULL;

	ps = kmalloc(sizeof(*ps), GFP_KERNEL);
	m->private = ps;
	if (!ps)
		return ERR_PTR(-ENOMEM);
	get_full_page_state(ps);
	ps->pgpgin /= 2;		/* sectors -> kbytes */
	ps->pgpgout /= 2;
	return (unsigned long *)ps + *pos;
}

static void *vmstat_next(struct seq_file *m, void *arg, loff_t *pos)
{
	(*pos)++;
	if (*pos >= ARRAY_SIZE(vmstat_text))
		return NULL;
	return (unsigned long *)m->private + *pos;
}

static int vmstat_show(struct seq_file *m, void *arg)
{
	unsigned long *l = arg;
	unsigned long off = l - (unsigned long *)m->private;

	seq_printf(m, "%s %lu\n", vmstat_text[off], *l);
	return 0;
}

static void vmstat_stop(struct seq_file *m, void *arg)
{
	kfree(m->private);
	m->private = NULL;
}

struct seq_operations vmstat_op = {
	.start	= vmstat_start,
	.next	= vmstat_next,
	.stop	= vmstat_stop,
	.show	= vmstat_show,
};

#endif /* CONFIG_PROC_FS */

static void __devinit init_page_alloc_cpu(int cpu)
{	
	// per cpu 数据
	struct page_state *ps = &per_cpu(page_states, cpu);
	memset(ps, 0, sizeof(*ps));
}
	
static int __devinit page_alloc_cpu_notify(struct notifier_block *self, 
				unsigned long action, void *hcpu)
{
	int cpu = (unsigned long)hcpu;
	switch(action) {
	case CPU_UP_PREPARE:
		init_page_alloc_cpu(cpu);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block __devinitdata page_alloc_nb = {
	.notifier_call	= page_alloc_cpu_notify,
};

void __init page_alloc_init(void)
{
	init_page_alloc_cpu(smp_processor_id());
	register_cpu_notifier(&page_alloc_nb);
}

/*
 * setup_per_zone_pages_min - called when min_free_kbytes changes.  Ensures 
 *	that the pages_{min,low,high} values for each zone are set correctly 
 *	with respect to min_free_kbytes.
 */
void setup_per_zone_pages_min(void)
{
	// 设置 每一个 ZONE 中 的 最小的 page 页个数：1024 kb 转 页数： 1024kb / 4kb
	unsigned long pages_min = min_free_kbytes >> (PAGE_SHIFT - 10);
	unsigned long lowmem_pages = 0; // 8GB 的页
	struct zone *zone;
	unsigned long flags;

	/* Calculate total number of !ZONE_HIGHMEM pages */
	for_each_zone(zone)
		if (!is_highmem(zone))  // x86 64 没有高位内存
			lowmem_pages += zone->present_pages;

	for_each_zone(zone) {
		// 1、为什么要用 锁来保证线程安全：因为这里除了在BSP 初始化时使用以外，还可以给用户态系统调用使用，zone 是公共的,SMP 系统下，多个 CPU 共享
		// 2、为什么要用自旋锁，同时关闭本地CPU 中断：因为多核共享，所以自旋锁用于防止多核 CPU 竞争，关中断的意义：以防止 本地CPU 在发生中断后调用 zone 的代码
		// 总结： 自旋锁 保证多核 的原子性，关中断 保证自身的代码路径的原子性
		spin_lock_irqsave(&zone->lru_lock, flags);
		if (is_highmem(zone)) {
			/*
			 * Often, highmem doesn't need to reserve any pages.
			 * But the pages_min/low/high values are also used for
			 * batching up page reclaim activity so we need a
			 * decent value here.
			 */
			int min_pages;

			min_pages = zone->present_pages / 1024;
			if (min_pages < SWAP_CLUSTER_MAX)
				min_pages = SWAP_CLUSTER_MAX;
			if (min_pages > 128)
				min_pages = 128;
			zone->pages_min = min_pages;
		} else {
			/* if it's a lowmem zone, reserve a number of pages 
			 * proportionate to the zone's size.
			 */
			// 内存小：pages_min 就小，内存大 ：pages_min 就大
			// DMA 和 NORMAL 的 zone 的 分母都不变，但是 DMA 的 present_pages < NORMAL 的 present_pages
			zone->pages_min = (pages_min * zone->present_pages) / 
			                   lowmem_pages;
		}
		// low 和 hign 都是根据 pages_min 来决定的，分别是 2 和 3 倍
		zone->pages_low = zone->pages_min * 2;
		zone->pages_high = zone->pages_min * 3;
		spin_unlock_irqrestore(&zone->lru_lock, flags);
	}
}

/*
 * min_free_kbytes_sysctl_handler - just a wrapper around proc_dointvec() so 
 *	that we can call setup_per_zone_pages_min() whenever min_free_kbytes 
 *	changes.
 */
int min_free_kbytes_sysctl_handler(ctl_table *table, int write, 
		struct file *file, void __user *buffer, size_t *length)
{
	proc_dointvec(table, write, file, buffer, length);
	setup_per_zone_pages_min();
	return 0;
}
