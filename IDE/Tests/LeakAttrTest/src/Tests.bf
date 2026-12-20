using System;
using System.Threading;

namespace LeakAttrTest
{
	class Payload
	{
		public int mValue = 42;
	}

	static class Tests
	{
		static Payload sKept ~ delete _;

		static int Scrub()
		{
			uint8[4096] buffer = ?;
			Internal.MemSet(&buffer, 0, buffer.Count);
			return buffer[100];
		}

		[Test]
		public static void A_Leaks()
		{
			Payload lost = new Payload();
			lost.mValue++;
		}

		[Test]
		public static void B_KeepsInStatic()
		{
			sKept = new Payload();
		}

		// Outlasts the 2 s collector period, so a leak not charged at A_Leaks' end would be charged here
		[Test]
		public static void C_Waits()
		{
			Test.Assert(Scrub() == 0);
			Thread.Sleep(2500);
		}

		[Test]
		public static void D_LeaksTwo()
		{
			Payload first = new Payload();
			Payload second = new Payload();
			first.mValue += second.mValue;
		}

		[Test]
		public static void E_Passes()
		{
			Test.Assert((sKept != null) && (sKept.mValue == 42));
		}
	}
}
