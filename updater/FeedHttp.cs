using System;
using System.Globalization;
using System.IO;
using System.Net;
using System.Threading;

internal static partial class Feed
{
    public sealed class RateLimited : IOException
    {
        public readonly long Reset;
        internal RateLimited(long reset) : base("GitHub rate limit until " + reset) { Reset = reset; }
    }

    private static long RetryAt(WebHeaderCollection headers)
    {
        long now = DateTimeOffset.UtcNow.ToUnixTimeSeconds(), reset, seconds;
        long until = now + 60;
        if (Int64.TryParse(headers["X-RateLimit-Reset"], out reset) && headers["X-RateLimit-Remaining"] == "0")
            until = Math.Max(until, reset);
        if (Int64.TryParse(headers["Retry-After"], out seconds))
            until = Math.Max(until, now + Math.Min(seconds, 86400));
        else
        {
            DateTimeOffset date;
            if (DateTimeOffset.TryParse(headers["Retry-After"], CultureInfo.InvariantCulture,
                    DateTimeStyles.AssumeUniversal, out date))
                until = Math.Max(until, date.ToUnixTimeSeconds());
        }
        return Math.Min(until, now + 86400);
    }

    private static bool Allowed(Uri uri, bool api)
    {
        if (!String.IsNullOrEmpty(uri.UserInfo)) return false;
#if TURBO_LAB
        if (uri.Scheme == "http" && uri.Host == "127.0.0.1")
            return uri.Authority == new Uri(api ? Trust.Api : Trust.Assets).Authority;
#endif
        if (uri.Scheme != "https" || !uri.IsDefaultPort) return false;
        if (api) return uri.Host == "api.github.com";
        return uri.Host == "github.com" || uri.Host == "release-assets.githubusercontent.com" ||
               uri.Host == "objects.githubusercontent.com";
    }

    private static WebHeaderCollection Fetch(string url, Stream output, long limit, bool exact, bool api)
    {
        Uri uri = new Uri(url);
        ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
        for (int redirect = 0; redirect <= 3; redirect++)
        {
            if (!Allowed(uri, api)) throw new InvalidDataException("Unexpected update host");
            var req = (HttpWebRequest)WebRequest.Create(uri);
            req.AllowAutoRedirect = false;
            req.UserAgent = "GModTurbo-Updater/1";
            req.Accept = api ? "application/vnd.github+json" : "application/octet-stream";
            req.Timeout = req.ReadWriteTimeout = api ? 8000 : 20000;
            using (var deadline = new Timer(delegate { req.Abort(); }, null,
                    limit > MaxManifest && !api ? 300000 : 20000, Timeout.Infinite))
            {
                HttpWebResponse response;
                try { response = (HttpWebResponse)req.GetResponse(); }
                catch (WebException e)
                {
                    using (var error = e.Response as HttpWebResponse)
                    {
                        if (error != null && ((int)error.StatusCode == 403 || (int)error.StatusCode == 429))
                            throw new RateLimited(RetryAt(error.Headers));
                    }
                    throw;
                }
                using (response)
                {
                    int status = (int)response.StatusCode;
                    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)
                    {
                        uri = new Uri(uri, response.Headers["Location"]);
                        continue;
                    }
                    if (status != 200 || response.ContentLength > limit ||
                        (exact && response.ContentLength >= 0 && response.ContentLength != limit))
                        throw new InvalidDataException("Incomplete or unexpected HTTP response");
                    using (var input = response.GetResponseStream())
                        CopyBounded(input, output, limit, exact ? limit : response.ContentLength);
                    return response.Headers;
                }
            }
        }
        throw new InvalidDataException("Too many update redirects");
    }

    private static void CopyBounded(Stream input, Stream output, long limit, long expected)
    {
        byte[] buffer = new byte[65536];
        int n;
        long total = 0;
        while ((n = input.Read(buffer, 0, buffer.Length)) != 0)
        {
            total += n;
            if (total > limit) throw new InvalidDataException("Exceeded declared size");
            output.Write(buffer, 0, n);
        }
        if (expected >= 0 && total != expected) throw new InvalidDataException("Incomplete data");
    }
}
