/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Atomic Operations
 */

#ifndef NOCT_ATOMIC_H
#define NOCT_ATOMIC_H

#define CPU_RELAX_BASE_INITIALIZER	((uint64_t)(int64_t)-1)

#if defined(__GNUC__) || defined(__ZCC__)

/* Atomically loads an integer with relaxed ordering. */
static INLINE int
atomic_load_relaxed_int(
	int *v)
{
	/* Loads the value without ordering constraints. */
	return __atomic_load_n(v, __ATOMIC_RELAXED);
}

/* Atomically loads a pointer with relaxed ordering. */
static INLINE void *
atomic_load_relaxed_ptr(
	void **p)
{
	/* Loads the pointer without ordering constraints. */
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}

/* Atomically loads an integer with acquire ordering. */
static INLINE int
atomic_load_acquire_int(
	int *v)
{
	/* Loads the value with acquire semantics. */
	return __atomic_load_n(v, __ATOMIC_ACQUIRE);
}

/* Atomically loads a pointer with acquire ordering. */
static INLINE void *
atomic_load_acquire_ptr(
	void **pp)
{
	/* Loads the pointer with acquire semantics. */
	return __atomic_load_n(pp, __ATOMIC_ACQUIRE);
}

/* Atomically stores an integer with release ordering. */
static INLINE void
atomic_store_release_int(
	int *p,
	int v)
{
	/* Publishes the integer value with release semantics. */
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/* Atomically stores a pointer with release ordering. */
static INLINE void
atomic_store_release_ptr(
	void **pp,
	void *v)
{
	/* Publishes the pointer value with release semantics. */
	__atomic_store_n(pp, v, __ATOMIC_RELEASE);
}

/* Atomically adds to an integer with acquire ordering. */
static INLINE int
atomic_fetch_add_acquire_int(
	int *v,
	int add)
{
	int old;

	/* Increments the integer with acquire semantics. */
	old = __atomic_fetch_add(v, add, __ATOMIC_ACQUIRE);

	/* Succeeded: returns the previous value. */
	return old;
}

/* Atomically adds to an integer with release ordering. */
static INLINE int
atomic_fetch_add_release_int(
	int *v,
	int add)
{
	int old;

	/* Increments the integer with release semantics. */
	old = __atomic_fetch_add(v, add, __ATOMIC_RELEASE);

	/* Succeeded: returns the previous value. */
	return old;
}

/* Atomically subtracts from an integer with acquire ordering. */
static INLINE int
atomic_fetch_sub_acquire_int(
	int *v,
	int sub)
{
	int old;

	/* Decrements the integer with acquire semantics. */
	old = __atomic_fetch_sub(v, sub, __ATOMIC_ACQUIRE);

	/* Succeeded: returns the previous value. */
	return old;
}

/* Atomically subtracts from an integer with release ordering. */
static INLINE int
atomic_fetch_sub_release_int(
	int *v,
	int sub)
{
	int old;

	/* Decrements the integer with release semantics. */
	old = __atomic_fetch_sub(v, sub, __ATOMIC_RELEASE);

	/* Succeeded: returns the previous value. */
	return old;
}

/* Atomically compares and exchanges a pointer. */
static INLINE bool
atomic_compare_exchange_ptr(
	void **pp,
	void **expected,
	void *desired)
{
	bool exchanged;

	/* Attempts the strong compare-and-exchange with acquire-release ordering. */
	exchanged = __atomic_compare_exchange_n(pp,
						expected,
						desired,
						false,
						__ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE);

	/* Succeeded: reports whether the pointer was updated. */
	return exchanged;
}

/* Acquires a spinlock. */
static INLINE void
atomic_spin_lock(
	int *lock)
{
	/* Spins until the lock word transitions from zero to one. */
	while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) != 0) {
		/* Waits with relaxed loads until the holder releases the lock. */
		while (__atomic_load_n(lock, __ATOMIC_RELAXED) != 0)
			;
	}
}

/* Releases a spinlock. */
static INLINE void
atomic_spin_unlock(
	int *lock)
{
	/* Clears the lock word with release semantics. */
	__atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

/* Emits a processor spin-wait hint. */
static INLINE void
cpu_relax(
	uint64_t *t)
{
	UNUSED_PARAMETER(t);

#if defined(__i386__) || defined(__x86_64__)
	/* PAUSE */
	__asm__ __volatile__("pause");
#elif defined(__arm__) || defined(__aarch64__)
	/* YIELD */
	__asm__ __volatile__("yield");
#elif defined(__powerpc__) || defined(__ppc__) || defined(__PPC__)
	/* Spin Loop Hint */
	__asm__ __volatile__("or 27,27,27");
#elif defined(__riscv)
#if defined(__riscv_zihintpause) || defined(__ZCC__)
	/* PAUSE */
	__asm__ __volatile__("pause");
#else
	/* PAUSE (FENCE W,0) for assemblers without Zihintpause */
	__asm__ __volatile__(".insn i 0x0F, 0, x0, x0, 0x010");
#endif
#endif
}

#elif defined(_MSC_VER)

#include <intrin.h>

/* Atomically loads an integer with relaxed ordering. */
static INLINE int
atomic_load_relaxed_int(
	int *v)
{
	/* Loads the value without ordering constraints. */
	return *(volatile int *)v;
}

/* Atomically loads a pointer with relaxed ordering. */
static INLINE void *
atomic_load_relaxed_ptr(
	void **p)
{
	/* Loads the pointer without ordering constraints. */
	return *(void * volatile *)p;
}

/* Atomically loads an integer with acquire ordering. */
static INLINE int
atomic_load_acquire_int(
	int *v)
{
#if defined(_M_ARM64)
	/* Loads the integer with acquire semantics on ARM64. */
	return __iso_volatile_load32((const volatile __int32 *)v);
#else
	int value;

	/* Reads the integer and prevents subsequent memory operations from reordering before it. */
	value = *(volatile int *)v;
	_ReadWriteBarrier();

	/* Succeeded: returns the loaded integer. */
	return value;
#endif
}

/* Atomically loads a pointer with acquire ordering. */
static INLINE void *
atomic_load_acquire_ptr(
	void **pp)
{
#if defined(_M_ARM64)
	/* Loads the pointer with acquire semantics on ARM64. */
	return (void *)__iso_volatile_load64((const volatile __int64 *)pp);
#else
	void *value;

	/* Reads the pointer and prevents subsequent memory operations from reordering before it. */
	value = *(void * volatile *)pp;
	_ReadWriteBarrier();

	/* Succeeded: returns the loaded pointer. */
	return value;
#endif
}

/* Atomically loads an integer with release ordering. */
static INLINE int
atomic_load_release_int(
	int *v)
{
	/* Orders prior memory operations before the load. */
	_ReadWriteBarrier();
	return *(volatile int *)v;
}

/* Atomically loads a pointer with release ordering. */
static INLINE void *
atomic_load_release_ptr(
	void **pp)
{
	/* Orders prior memory operations before the load. */
	_ReadWriteBarrier();
	return *(void * volatile *)pp;
}

/* Atomically stores an integer with release ordering. */
static INLINE void
atomic_store_release_int(
	int *p,
	int v)
{
#if defined(_M_ARM64)
	/* Publishes the integer with volatile store on ARM64. */
	__iso_volatile_store32((volatile __int32 *)p, v);
#else
	/* Orders prior writes before publishing the integer. */
	_ReadWriteBarrier();
	*(volatile int *)p = v;
#endif
}

/* Atomically stores a pointer with release ordering. */
static INLINE void
atomic_store_release_ptr(
	void **pp,
	void *v)
{
#if defined(_M_ARM64)
	/* Publishes the pointer with volatile store on ARM64. */
	__iso_volatile_store64((volatile __int64 *)pp, (__int64)v);
#else
	/* Orders prior writes before publishing the pointer. */
	_ReadWriteBarrier();
	*(void * volatile *)pp = v;
#endif
}

/* Atomically adds to an integer with acquire ordering. */
static INLINE int
atomic_fetch_add_acquire_int(
	int *v,
	int add)
{
	/* Increments the integer atomically. */
	return _InterlockedExchangeAdd((volatile long *)v, add);
}

/* Atomically adds to an integer with release ordering. */
static INLINE int
atomic_fetch_add_release_int(
	int *v,
	int add)
{
	/* Increments the integer atomically. */
	return _InterlockedExchangeAdd((volatile long *)v, add);
}

/* Atomically subtracts from an integer with acquire ordering. */
static INLINE int
atomic_fetch_sub_acquire_int(
	int *v,
	int sub)
{
	/* Decrements the integer atomically. */
	return _InterlockedExchangeAdd((volatile long *)v, -sub);
}

/* Atomically subtracts from an integer with release ordering. */
static INLINE int
atomic_fetch_sub_release_int(
	int *v,
	int sub)
{
	/* Decrements the integer atomically. */
	return _InterlockedExchangeAdd((volatile long *)v, -sub);
}

/* Atomically compares and exchanges a pointer. */
static INLINE bool
atomic_compare_exchange_ptr(
	void **pp,
	void **expected,
	void *desired)
{
	void *old;

	/* Attempts the interlocked pointer exchange against the expected value. */
	old = _InterlockedCompareExchangePointer((void * volatile *)pp, desired, *expected);

	/* Reports success when the slot held the expected pointer. */
	if (old == *expected)
		return true;

	/* Updates expected with the observed value on failure. */
	*expected = old;

	/* Reports that the exchange did not occur. */
	return false;
}

/* Acquires a spinlock. */
static INLINE void
atomic_spin_lock(
	int *lock)
{
	/* Spins until the lock word transitions from zero to one. */
	while (_InterlockedExchange((volatile long *)lock, 1) != 0) {
		/* Waits until the holder clears the lock word. */
		while (*(volatile int *)lock != 0)
			;
	}
}

/* Releases a spinlock. */
static INLINE void
atomic_spin_unlock(
	int *lock)
{
	/* Orders prior writes before clearing the lock word. */
	_ReadWriteBarrier();
	*(volatile int *)lock = 0;
}

/* Emits a processor spin-wait hint. */
static INLINE void
cpu_relax(
	uint64_t *t)
{
	UNUSED_PARAMETER(t);

#if defined(_M_IX86) || defined(_M_X64)
	/* PAUSE */
	_mm_pause();
#elif defined(_M_ARM64)
	/* YIELD */
	__yield();
#endif
}

#endif	/* _MSC_VER */

#endif	/* NOCT_ATOMIC_H */
