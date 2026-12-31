import java.io.Serializable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.locks.Lock;
import java.util.concurrent.locks.ReadWriteLock;
import java.util.concurrent.locks.ReentrantReadWriteLock;

public class ReadWriteLockTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        ReentrantReadWriteLock rw = new ReentrantReadWriteLock();
        check(rw instanceof ReadWriteLock, "ReadWriteLock");

        // Covariant return types: ReadLock and WriteLock
        ReentrantReadWriteLock.ReadLock rl = rw.readLock();
        ReentrantReadWriteLock.WriteLock wl = rw.writeLock();
        check(rl instanceof Lock && rl instanceof Serializable, "ReadLock ifaces");
        check(wl instanceof Lock && wl instanceof Serializable, "WriteLock ifaces");

        // Read lock reentrancy + counts
        check(!rw.isWriteLocked() && !rw.isWriteLockedByCurrentThread(), "not write locked");
        check(rw.getReadLockCount() == 0 && rw.getReadHoldCount() == 0, "read count 0");
        rl.lock();
        rl.lock();
        check(rw.getReadLockCount() == 2 && rw.getReadHoldCount() == 2, "read count 2");
        check(!wl.tryLock(), "write tryLock blocked by reader");
        rl.unlock();
        check(rw.getReadLockCount() == 1 && rw.getReadHoldCount() == 1, "read count 1");
        rl.unlock();
        check(rw.getReadLockCount() == 0 && rw.getReadHoldCount() == 0, "read count 0 after unlock");

        // Write lock reentrancy + downgrade to read lock
        wl.lock();
        check(rw.isWriteLocked() && rw.isWriteLockedByCurrentThread(), "write locked");
        check(wl.isHeldByCurrentThread() && wl.getHoldCount() == 1 && rw.getWriteHoldCount() == 1, "write hold 1");
        wl.lock();
        check(wl.getHoldCount() == 2 && rw.getWriteHoldCount() == 2, "write hold 2");
        // Downgrade: writer acquires read lock while holding write lock
        check(rl.tryLock(), "writer downgrade tryLock");
        check(rw.getReadLockCount() == 1 && rw.getReadHoldCount() == 1, "downgraded read hold 1");
        wl.unlock();
        wl.unlock();
        check(!rw.isWriteLocked() && rw.getReadLockCount() == 1, "write released, read still held");
        rl.unlock();
        check(rw.getReadLockCount() == 0, "all unlocked");

        // Unlock when not held throws IllegalMonitorStateException
        boolean threwR = false;
        try { rl.unlock(); } catch (IllegalMonitorStateException e) { threwR = true; }
        check(threwR, "read unlock IMSE");
        boolean threwW = false;
        try { wl.unlock(); } catch (IllegalMonitorStateException e) { threwW = true; }
        check(threwW, "write unlock IMSE");

        // Cross-thread exclusion: writer excludes reader, concurrent readers allowed
        wl.lock();
        AtomicInteger readerTry = new AtomicInteger(-1);
        Thread t1 = new Thread(() -> readerTry.set(rl.tryLock() ? 1 : 0));
        t1.start();
        t1.join();
        check(readerTry.get() == 0, "other thread read tryLock must fail while write locked");
        wl.unlock();

        // Two readers concurrently hold readLock
        CountDownLatch bothIn = new CountDownLatch(2);
        CountDownLatch release = new CountDownLatch(1);
        AtomicInteger maxReaders = new AtomicInteger(0);
        Runnable readerTask = () -> {
            rl.lock();
            try {
                int c = rw.getReadLockCount();
                int prev;
                do { prev = maxReaders.get(); } while (c > prev && !maxReaders.compareAndSet(prev, c));
                bothIn.countDown();
                try { release.await(5, TimeUnit.SECONDS); } catch (InterruptedException ignored) {}
            } finally {
                rl.unlock();
            }
        };
        Thread r1 = new Thread(readerTask);
        Thread r2 = new Thread(readerTask);
        r1.start();
        r2.start();
        check(bothIn.await(5, TimeUnit.SECONDS), "two concurrent readers entered");
        check(maxReaders.get() >= 2, "max concurrent readers >= 2");
        release.countDown();
        r1.join();
        r2.join();
        check(rw.getReadLockCount() == 0, "concurrent readers unlocked");

        // Interface Lock dispatch
        Lock ilock = ((ReadWriteLock) rw).readLock();
        ilock.lock();
        check(rw.getReadLockCount() == 1, "interface lock");
        ilock.unlock();
        check(rw.getReadLockCount() == 0, "interface unlock");

        // TimeUnit.convert + toMinutes/toHours/toDays
        check(TimeUnit.MILLISECONDS.convert(2L, TimeUnit.SECONDS) == 2000L, "ms from s");
        check(TimeUnit.SECONDS.convert(2500L, TimeUnit.MILLISECONDS) == 2L, "s from ms");
        check(TimeUnit.NANOSECONDS.convert(Long.MAX_VALUE, TimeUnit.DAYS) == Long.MAX_VALUE, "sat max");
        check(TimeUnit.NANOSECONDS.convert(Long.MIN_VALUE, TimeUnit.DAYS) == Long.MIN_VALUE, "sat min");
        check(TimeUnit.SECONDS.toMinutes(125L) == 2L, "toMinutes");
        check(TimeUnit.MINUTES.toHours(125L) == 2L, "toHours");
        check(TimeUnit.HOURS.toDays(50L) == 2L, "toDays");

        System.out.println("RWLOCK_OK");
    }
}
