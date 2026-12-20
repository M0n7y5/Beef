using System;

namespace Tests
{
	class TimeZones
	{
#if BF_PLATFORM_LINUX
		[CLink]
		static extern int32 unsetenv(char8* name);

		static DateTime Utc(int year, int month, int day, int hour, int minute) => DateTime.SpecifyKind(DateTime(year, month, day, hour, minute, 0), .Utc);

		static TimeSpan LocalOffset(DateTime utc) => utc.ToLocalTime() - DateTime(utc.Ticks);

		// ClearCachedData leaves the old cache to threads that may still read it, and this test has none
		static void ResetLocalZone()
		{
			let prevCache = TimeZoneInfo.[Friend]s_cachedData;
			TimeZoneInfo.ClearCachedData();
			delete prevCache;
		}

		// POSIX TZ strings need no zoneinfo files, so the test pins its zones on any machine
		[Test]
		public static void TestLocalZoneFollowsTZ()
		{
			String prevTZ = scope .();
			bool hadTZ = Environment.GetEnvironmentVariable("TZ", prevTZ) case .Ok;
			defer
			{
				if (hadTZ)
					Environment.SetEnvironmentVariable("TZ", prevTZ);
				else
					unsetenv("TZ");
				ResetLocalZone();
			}

			Environment.SetEnvironmentVariable("TZ", "CET-1CEST,M3.5.0,M10.5.0/3");
			ResetLocalZone();
			let central = TimeZoneInfo.Local;
			Test.Assert(central.Id == "CET-1CEST,M3.5.0,M10.5.0/3");
			Test.Assert(central.StandardName == "CET");
			Test.Assert(central.DaylightName == "CEST");
			Test.Assert(central.BaseUtcOffset == TimeSpan(1, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 1, 15, 12, 0)) == TimeSpan(1, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 7, 15, 12, 0)) == TimeSpan(2, 0, 0));
			Test.Assert(LocalOffset(Utc(1995, 7, 15, 12, 0)) == TimeSpan(2, 0, 0));
			Test.Assert(LocalOffset(Utc(2150, 1, 15, 12, 0)) == TimeSpan(1, 0, 0));
			Test.Assert(LocalOffset(Utc(2150, 7, 15, 12, 0)) == TimeSpan(2, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 3, 29, 0, 59)) == TimeSpan(1, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 3, 29, 1, 0)) == TimeSpan(2, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 10, 25, 0, 59)) == TimeSpan(2, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 10, 25, 1, 0)) == TimeSpan(1, 0, 0));
			Test.Assert(central.IsDaylightSavingTime(Utc(2026, 7, 15, 12, 0)));
			Test.Assert(!central.IsDaylightSavingTime(Utc(2026, 1, 15, 12, 0)));
			Test.Assert(DateTime.SpecifyKind(DateTime(2026, 7, 15, 14, 0, 0), .Local).ToUniversalTime() == Utc(2026, 7, 15, 12, 0));
			Test.Assert(central.IsInvalidTime(DateTime(2026, 3, 29, 2, 30, 0)));
			Test.Assert(central.IsAmbiguousTime(DateTime(2026, 10, 25, 2, 30, 0)));
			Test.Assert(!central.IsAmbiguousTime(DateTime(2026, 10, 25, 3, 30, 0)));

			Environment.SetEnvironmentVariable("TZ", "AEST-10AEDT,M10.1.0,M4.1.0/3");
			ResetLocalZone();
			Test.Assert(LocalOffset(Utc(2026, 1, 15, 12, 0)) == TimeSpan(11, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 7, 15, 12, 0)) == TimeSpan(10, 0, 0));
			Test.Assert(LocalOffset(Utc(2026, 12, 31, 20, 0)) == TimeSpan(11, 0, 0));

			Environment.SetEnvironmentVariable("TZ", "IST-5:30");
			ResetLocalZone();
			Test.Assert(LocalOffset(Utc(2026, 7, 15, 12, 0)) == TimeSpan(5, 30, 0));
			Test.Assert(!TimeZoneInfo.Local.SupportsDaylightSavingTime);

			Environment.SetEnvironmentVariable("TZ", "UTC0");
			ResetLocalZone();
			Test.Assert(TimeZoneInfo.Local.Id == "UTC");
			Test.Assert(LocalOffset(Utc(2026, 7, 15, 12, 0)) == TimeSpan.Zero);
		}
#endif
	}
}
