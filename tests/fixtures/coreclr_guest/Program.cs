using System;
using System.Collections.Generic;
using System.Threading;

namespace CoreClrGuest
{
    internal static class Program
    {
        private const int ExpectedExit = 42;

        private static int ComputeSum(int n)
        {
            int sum = 0;
            for (int i = 1; i <= n; i++)
            {
                sum += i * i;
            }
            return sum;
        }

        private static int Main(string[] args)
        {
            // Compute in managed code.
            int sum = ComputeSum(1000);

            // Exercise the thread pool / a real OS thread.
            int threaded = 0;
            Thread t = new Thread(() =>
            {
                for (int i = 0; i < 500; i++)
                {
                    Interlocked.Increment(ref threaded);
                }
            });
            t.Start();
            t.Join();

            // Allocate a batch of objects and force a full GC.
            var list = new List<object>();
            for (int i = 0; i < 4096; i++)
            {
                list.Add(new object());
            }
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();

            Console.WriteLine("CORECLR_FIXTURE: sum=" + sum);
            Console.WriteLine("CORECLR_FIXTURE: threaded=" + threaded);
            Console.WriteLine("CORECLR_FIXTURE: allocated=" + list.Count);
            Console.WriteLine("CORECLR_FIXTURE: gc=" + GC.CollectionCount(0));

            bool ok = sum == 333833500 && threaded == 500 && list.Count == 4096;
            return ok ? ExpectedExit : 1;
        }
    }
}
