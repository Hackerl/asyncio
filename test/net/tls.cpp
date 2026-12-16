#include <catch_extensions.h>
#include <asyncio/net/tls.h>
#include <asyncio/net/stream.h>

constexpr auto CACert = R"(-----BEGIN CERTIFICATE-----
MIIDpzCCAo+gAwIBAgIUdLWr14YVyUTYfjib4w/pUyTd1vkwDQYJKoZIhvcNAQEL
BQAwYzELMAkGA1UEBhMCQ04xETAPBgNVBAgMCHByb3ZpbmNlMQ0wCwYDVQQHDARj
aXR5MRUwEwYDVQQKDAxvcmdhbml6YXRpb24xDjAMBgNVBAsMBWdyb3VwMQswCQYD
VQQDDAJDQTAeFw0yNjEyMTAwNzUwMDNaFw0zNjEyMDcwNzUwMDNaMGMxCzAJBgNV
BAYTAkNOMREwDwYDVQQIDAhwcm92aW5jZTENMAsGA1UEBwwEY2l0eTEVMBMGA1UE
CgwMb3JnYW5pemF0aW9uMQ4wDAYDVQQLDAVncm91cDELMAkGA1UEAwwCQ0EwggEi
MA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQCNYz+k7ol+D3WwK7I1xVWdbpL7
S8NKD1ajOdtjTPABfz8dLwffmG0cKn3v4pOok+zznIZutJDtYpj9LgowBhd0t9/9
EcARfbCqnfkKC7A+vjtZ5Hfl0EtVZOfMKXvtA7OM9OlQS7Jaz4rAUk3dbNLY5UHx
OwI6JOA0+rT9UC9VO2y+WhfGwC8XJcZmbwOIFfsasXQMskEyUgaApnRhaG11yEey
S6ARrJs15LeuBozqTeRuyr+T3SiBubwzh2eZXm6cMXdFM4gT8aDEftrRMi8jd7Wv
KuCfAc8ntsdKDZ117dotQPXCtzXUVZR3ix9eOYUCtqiNoy5+6i6JLylFdRfrAgMB
AAGjUzBRMB0GA1UdDgQWBBRWyzB4Cinb29rMrWEQYAhD+PCujzAfBgNVHSMEGDAW
gBRWyzB4Cinb29rMrWEQYAhD+PCujzAPBgNVHRMBAf8EBTADAQH/MA0GCSqGSIb3
DQEBCwUAA4IBAQA+EbsPtXZgn1DM3xzVUIk4XVPDg9oJsoWKce5ZimNb5d4BF2+H
shnqf4+VusN4STMmivBTpMJQAM9guwxNOKqhqhtOd8z8B+RlQuHNStn9LroiTwMW
bAGGmAvUDCOufFPdBBbpifPoHN59XKkCmDzcSP2xf+emDVsf2edxtsN8v9EIdHW4
ZRZ44KFyPanPSUJj6DVpk+wd7aIIdh/URlw9gx8ExXsjEYOxS6044QxquU5MQQdN
TlpwK9DbdphwM4qJ3d2+HGRyjyrw/i8oobcGl+bkr5PwTxTYs9wN0O2q64ntkORD
09kkinmtzLS9uE+37xi3SddnlyrBOD+3bN4f
-----END CERTIFICATE-----)";

constexpr auto ServerCert = R"(-----BEGIN CERTIFICATE-----
MIIDyzCCArOgAwIBAgIURizCJU7RlgwmPnZw0TGRZOR4Vv8wDQYJKoZIhvcNAQEL
BQAwYzELMAkGA1UEBhMCQ04xETAPBgNVBAgMCHByb3ZpbmNlMQ0wCwYDVQQHDARj
aXR5MRUwEwYDVQQKDAxvcmdhbml6YXRpb24xDjAMBgNVBAsMBWdyb3VwMQswCQYD
VQQDDAJDQTAeFw0yNjEyMTAwNzUwMDNaFw0zNjEyMDcwNzUwMDNaMGoxCzAJBgNV
BAYTAkNOMREwDwYDVQQIDAhwcm92aW5jZTENMAsGA1UEBwwEY2l0eTEVMBMGA1UE
CgwMb3JnYW5pemF0aW9uMQ4wDAYDVQQLDAVncm91cDESMBAGA1UEAwwJbG9jYWxo
b3N0MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAqD1qtXjCWFyj/SxV
Lr2iHniJAU6zxIFTU3aRA32FhiF9LWQavudvUTmtFKRT2E8WgwObIaGnR7fXz3Zb
ESUXdJDYrK+RPtPZdX16A24SwkszVtK2LCJ5CqdruMDTrp49BbVjHT6bizHuiOfl
SMLuLywaZdbwTlV8C5Yay/3TogdIbJQtD5N5bCg2ZmU1tJW3uxqWeeMnXRAoKPgj
cBftltZ/zhoalt2gl4aEEP78ljMsedf1pLUU/MA+CIhiN52EkTcxOY4rtAzmjTJm
DOLp8pFKQoUq6l+W20FSFkMkxm1KzunKYKGdMFbxzYLU990AZHZ6gEFOqkooTqlw
wuwlpwIDAQABo3AwbjAsBgNVHREEJTAjgglsb2NhbGhvc3SHBH8AAAGHEAAAAAAA
AAAAAAAAAAAAAAEwHQYDVR0OBBYEFOZAN+YOrsDXPWhTQkFBgCqTHtL2MB8GA1Ud
IwQYMBaAFFbLMHgKKdvb2sytYRBgCEP48K6PMA0GCSqGSIb3DQEBCwUAA4IBAQBl
wXoO39c/VlDnNugj8Hg5CeDUEOjNRTDq1A1tkn0TP1AS5cMzIVClxOpYJw0JsqH7
dr+wjrELdHgDSnUiQBswH9NfV+bqoimWmGbckwX2kpLAhWxmgX1f6RFjoYd8lyI7
cHNPxpCibMeyJxn+SSiu/Jp4ekXjD9vPVLkgopv92RfF7ajxr2gUP8d9fG/kDVxd
nJUKHfU2OQ1qq9schRd+KIjGvNQ3+e2iZIY4zVnrEMihHPbN+6GZ2HetsDYbcWzb
n/hoEp2oMCE/PDx74JDKY7dIOyK91Bz/9JfWNt7llYllGNGTMOZAFfAR0/ffXwXI
Rc4DQnjjtYqdbmHIsAh2
-----END CERTIFICATE-----)";

constexpr auto ServerKey = R"(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCoPWq1eMJYXKP9
LFUuvaIeeIkBTrPEgVNTdpEDfYWGIX0tZBq+529ROa0UpFPYTxaDA5shoadHt9fP
dlsRJRd0kNisr5E+09l1fXoDbhLCSzNW0rYsInkKp2u4wNOunj0FtWMdPpuLMe6I
5+VIwu4vLBpl1vBOVXwLlhrL/dOiB0hslC0Pk3lsKDZmZTW0lbe7GpZ54yddECgo
+CNwF+2W1n/OGhqW3aCXhoQQ/vyWMyx51/WktRT8wD4IiGI3nYSRNzE5jiu0DOaN
MmYM4unykUpChSrqX5bbQVIWQyTGbUrO6cpgoZ0wVvHNgtT33QBkdnqAQU6qSihO
qXDC7CWnAgMBAAECggEANjBaD4uO5ZEpTOGbqktwTWo7js0/v9p78VUuTjZ+7H4a
6KTmrHi09S+jnRN04iZPNPHTZNjBnasMewk/Od19mZESCUUffmIUF/DLfRFWP3ij
V6LVBJAx9omIe+C4DfVv6EfNXd0Nkp8JmtU+l9oZh94nvoelrUWBh+XYSb4/DV/P
EClGczWGAdjiLgNzebx3CRxFRXqpGmGj7EX8pZIY6gOaNzbFAAknb4HM6PWc9Goj
M9tqhx33gxlE5qKV4YNR/go+tR7bBNVaVTUkBBD+3XGHWWqQzREwRRL5h76JLbC6
OZU3b68nlKvv5iUIP7Zuo/+dFWhaofKz//QAFSkDwQKBgQDgL3V/2U+Fq4/je9kE
8CbTo/7PqxTWpN2YyTCvJH1FFGiftdXTCuD3/Oy7Y+m2xBgYKssReHL+HmrI/l9f
2bFj8ksDPHl/V2TBD55Slo5xlB5JljzyZ2nLxwn4qCO8gh9456dHN1EtNSYiQy5c
W3FXus54yUe4v7+tdcotLxSixwKBgQDAHXy0v9pCFFx2Sx+kp9yGz3rHbet/zE7c
rRGmxoUNoKHyvK4HaByiGHUUt/efOXrOeoIGxCldpNobrE+9AiOIL33xh0d8Zr4P
EnNBl8Pyf/08Fh698W4O0fXm4H8hfOFKrXqaGIKqm5hfdOz7bwsPDNs7fXLieT3S
iIoUbHmGIQKBgQCUHWbxD/8lHmNTdYi9ZXkRjSEVzT9YTNaHUi1TGbWWBVTWaAmc
hGx8C2PQrsND2CzfEq7VnRHEaQ4+OymCJ0627Oa4faT8CB5uG0aL5CK6UZTtI1Cj
CsXwN1GUMmph6kqm085GE/sS9jF6o44mwNeSkb5GOR2kpzMZhGAOGDP3EwKBgHTc
+xEQa3oq3Jvw0szcd59h8rQBv3G8HHTMqqIivKkvf5QjBlHnGRPZgM8boXuwAW48
w3/OL8ORFkQjK1Y0SNz81sXnnqqj7RVKCeZqpX2MMcUtR4IPrP1C5yyMf4klZ/5/
TMcUBdg2UhgvDkFcqQN8tJeZlhsB2YOKH0SRP9NBAoGAHawBxN6dH7WtEE5EpERk
BkFuKfTNxszixsr9/3Gq7T3itsD/GtEtIZvQCqRZeCFP3NuhWD5i6QXgqth+VaUy
xmmn604FI2MHrKQ0xQk5iUXvSQtR1iduURH575W9VlDGAlkEMZ5CWrx+Gt4Fc9Wx
PFOslT3cFmyYLVfwLOI7eFo=
-----END PRIVATE KEY-----)";

constexpr auto ClientCert = R"(-----BEGIN CERTIFICATE-----
MIIDpTCCAo2gAwIBAgIURizCJU7RlgwmPnZw0TGRZOR4VwAwDQYJKoZIhvcNAQEL
BQAwYzELMAkGA1UEBhMCQ04xETAPBgNVBAgMCHByb3ZpbmNlMQ0wCwYDVQQHDARj
aXR5MRUwEwYDVQQKDAxvcmdhbml6YXRpb24xDjAMBgNVBAsMBWdyb3VwMQswCQYD
VQQDDAJDQTAeFw0yNjEyMTAwNzUwMDNaFw0zNjEyMDcwNzUwMDNaMGcxCzAJBgNV
BAYTAkNOMREwDwYDVQQIDAhwcm92aW5jZTENMAsGA1UEBwwEY2l0eTEVMBMGA1UE
CgwMb3JnYW5pemF0aW9uMQ4wDAYDVQQLDAVncm91cDEPMA0GA1UEAwwGY2xpZW50
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAp8+66f5LYTm1UavNTHNg
0pFuO+8SVUIlPJ7h/J46/3svJTS74OX54RjAJ8943IYxc2vq0ZEzOUTMCbJxISZd
ggAjdf9bJRyoaHi+wcjI7p87Lt3EKuvSmeRxBVN/8L+2JcIsh7mjCIOaAcdcBE4Z
DdxhWzlq2rWFDg95Ji4czVxNHaj0liI1SosQrheH1heWx4QFnO30AB0kIEKmNvwX
4HW5ZVhFye+cJBAKhOxQ5mHXX3KJvQ/JAIEar/nO6vwrUjFncG9aUIud32d6Nuor
8kCiNBV64/EZeutj3M6MqHwgv6oMKx+c5M61LkbkpRTboZIj+/U97y0/eEjwjaU5
IwIDAQABo00wSzAJBgNVHRMEAjAAMB0GA1UdDgQWBBSQmR4SojKEEwzgBgyCYkcQ
3da9PzAfBgNVHSMEGDAWgBRWyzB4Cinb29rMrWEQYAhD+PCujzANBgkqhkiG9w0B
AQsFAAOCAQEAFzuEuOn0VZRH18A63vhmqczs2AOE3qWAvQp9M5Lx2jnuc7I7np+Z
oVh1MWJ7Ny1vZG793+GDedxVE0QnwFJCOpkyZLOgiw8dmjioouO/bmTp10OyP/bk
y7D3PqsDxQ3Vubt90XB+rqUeaCXOKzhFhy7oXIWRLv72JIpL7650kthuzYK7vqZJ
N0VcqbwNMWLH99i4UAMdDcT9DuejTI8giYP8be2TrX8to0Qzcx2UMftNEaUsxQ0A
7ppInvO6fa3kSu46lDFWFaSKbyk65L+qK7TVa6XgY1ADyUWtnRlxjB9ExS/F8Dzy
rvk4CdtvCts/8nGwhTR6fyGesGVCYVOczw==
-----END CERTIFICATE-----)";

constexpr auto ClientKey = R"(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCnz7rp/kthObVR
q81Mc2DSkW477xJVQiU8nuH8njr/ey8lNLvg5fnhGMAnz3jchjFza+rRkTM5RMwJ
snEhJl2CACN1/1slHKhoeL7ByMjunzsu3cQq69KZ5HEFU3/wv7YlwiyHuaMIg5oB
x1wEThkN3GFbOWratYUOD3kmLhzNXE0dqPSWIjVKixCuF4fWF5bHhAWc7fQAHSQg
QqY2/BfgdbllWEXJ75wkEAqE7FDmYddfcom9D8kAgRqv+c7q/CtSMWdwb1pQi53f
Z3o26ivyQKI0FXrj8Rl662PczoyofCC/qgwrH5zkzrUuRuSlFNuhkiP79T3vLT94
SPCNpTkjAgMBAAECggEAEvRBThldQEUOuC5/M3RmFO086zjB9FlSmrnuF+TIuynv
FZ+9h4B9Ady+z4BSoW3oJfukJo7k9JdTCIFcNSdVMSV82+C/gGiak6TtFDbujcKf
Ilhaxjz5U6KG1YLXP5ptI29ULPGzJXdf13WXbMZkHrmr/BbMfUQ6xsTJT/OuEyUm
jn3BWtflQ02S+Fbn+yO+0U7zgUw7lGcs39H4jzg74BQvn/mNKtHvUn97qg6mhPBE
TdlCgzlIenB6HsQ6ROdhK+HXE9ihpPSZnh2bJ61/6Y45TPQsVkpW0BIuNLZDerKT
HgRBaTm+OB4+I5apUykYsk4v29WP9fMOmAOnZcSSWQKBgQDao+vFiKndE6uwoKh2
S/mNXLxJkTj4yAUnzzzCAZ3oacJG28NpFuPLiaRQUly1z+sZ7fgw4RwnZRYisUvw
VNnSAcn/f4KuQaQf16vgLpcBVTiah8FWTRl/Acq9jsRLVExDCVt2v8ojcPgZsSaG
BiMGCCY8U2uum/uPH+EzxkV+tQKBgQDEfGEvWs1WCkzBBEAas96K6HoT20yCG6yj
yEvFnk1OJtJx1CNIy4/9Icy0tu+6gQMVcXhOQoW/A0kmS0IstNtMwz6TWr/G68Uz
NmPXjA33lspBx3Xi9NcgkCA8kCu/pyPNgatShI01PDY1+t48sFw680A7R+43jpLc
nChatTrndwKBgC94SZdgvaifPbaimxDcG/mCOesrGZiCLQRgrUtd+H/efmzOCBZH
/vtRDhjWWQSseNnvXeSW63ruKqkrn1Y1xfkfpFDRyXi2DcFQHSQWWXjTnO+ILATl
xnRZ2j/fwGSuj8Q6Qt58c5HQVD2XxcpxiKclm8+bORT3Dt4bSNTp5mrFAoGBAIWf
NJR4wvXFcWc+Vb4THsAG06aXV9OPsHt9ppIRUu9YFXvV0d0amqSCDO3FDwkd3ZQC
o9dNBBnfySpiufEfWZg9m1uoto04H9bxITsgAwuin4/WbsRWz8pUWaf2P9pJd161
1WX7wPA4L4HMRsCtCzwH22G1TDq6GgQvqn3ti86HAoGAYbbqyA4r4+JXJyZviK2Q
jzQPi4e530uKPe7FA6w0ZFt4m8xJopk6I7L48BuWOKKS9fRaQiZJq2KAbzmvq2UR
FHSBxSSiKLslUKNlhqfN0l7W+3FpY0CopPqX0qpkMlOrpsOoWsXYk38Nl6VGaDOZ
kG2Tk45rOptWNMzJkor/k4U=
-----END PRIVATE KEY-----)";

ASYNC_TEST_CASE("tls stream", "[net::tls]") {
    const auto rootCAs = co_await asyncio::error::guard(asyncio::net::tls::Certificate::load(CACert));

    auto serverChain = co_await asyncio::error::guard(asyncio::net::tls::Certificate::load(ServerCert));
    auto serverKey = co_await asyncio::error::guard(asyncio::net::tls::PrivateKey::load(ServerKey));

    auto serverContext = co_await asyncio::error::guard(
        asyncio::net::tls::ServerConfig{}
        .verifyClient(true)
        .rootCAs(rootCAs)
        .certKeyPairs({{.chain = std::move(serverChain), .key = std::move(serverKey)}})
        .build()
    );

    auto clientChain = co_await asyncio::error::guard(asyncio::net::tls::Certificate::load(ClientCert));
    auto clientKey = co_await asyncio::error::guard(asyncio::net::tls::PrivateKey::load(ClientKey));

    auto clientContext = co_await asyncio::error::guard(
        asyncio::net::tls::ClientConfig{}
        .rootCAs(rootCAs)
        .certKeyPairs({{.chain = std::move(clientChain), .key = std::move(clientKey)}})
        .build()
    );

    auto listener = co_await asyncio::error::guard(asyncio::net::TCPListener::listen("127.0.0.1", 0));
    const auto address = co_await asyncio::error::guard(listener.address());

    auto [server, client] = co_await asyncio::error::guard(all(
        listener.accept().andThen([&](asyncio::net::TCPStream &&stream) {
            return asyncio::net::tls::accept(std::move(stream), std::move(serverContext));
        }),
        asyncio::net::TCPStream::connect(address).andThen([&](asyncio::net::TCPStream &&stream) {
            return asyncio::net::tls::connect(std::move(stream), std::move(clientContext), "127.0.0.1");
        })
    ));

    const auto input = GENERATE(take(1, randomBytes(1, 102400)));

    SECTION("read") {
        auto task = server.writeAll(input);

        std::vector<std::byte> data(input.size());

        REQUIRE(co_await client.readExactly(data));
        co_await asyncio::error::guard(std::move(task));

        REQUIRE(data == input);
    }

    SECTION("write") {
        std::vector<std::byte> data(input.size());

        auto task = server.readExactly(data);

        REQUIRE(co_await client.writeAll(input));
        co_await asyncio::error::guard(std::move(task));

        REQUIRE(data == input);
    }

    SECTION("shutdown") {
        {
            auto task = client.shutdown();

            std::array<std::byte, 1024> data{};
            REQUIRE(co_await server.read(data) == 0);
            REQUIRE(co_await task);
        }

        {
            auto task = server.writeAll(input);

            std::vector<std::byte> data(input.size());

            REQUIRE(co_await client.readExactly(data));
            REQUIRE(co_await task);
            REQUIRE(data == input);
        }
    }

    SECTION("close") {
        auto task = client.close();

        std::array<std::byte, 1024> data{};
        REQUIRE(co_await server.read(data) == 0);

        co_await asyncio::error::guard(server.shutdown());
        REQUIRE(co_await task);
    }
}

ASYNC_TEST_CASE("tls server name", "[net::tls]") {
    const auto rootCAs = co_await asyncio::error::guard(asyncio::net::tls::Certificate::load(CACert));

    auto serverChain = co_await asyncio::error::guard(asyncio::net::tls::Certificate::load(ServerCert));
    auto serverKey = co_await asyncio::error::guard(asyncio::net::tls::PrivateKey::load(ServerKey));

    auto serverContext = co_await asyncio::error::guard(
        asyncio::net::tls::ServerConfig{}
        .certKeyPairs({{.chain = std::move(serverChain), .key = std::move(serverKey)}})
        .build()
    );

    auto clientContext = co_await asyncio::error::guard(
        asyncio::net::tls::ClientConfig{}
        .rootCAs(rootCAs)
        .build()
    );

    auto listener = co_await asyncio::error::guard(asyncio::net::TCPListener::listen("127.0.0.1", 0));
    const auto address = co_await asyncio::error::guard(listener.address());

    auto task = listener.accept().andThen([&](asyncio::net::TCPStream &&stream) {
        return asyncio::net::tls::accept(std::move(stream), std::move(serverContext));
    });

    SECTION("matching name") {
        const auto name = GENERATE("localhost", "127.0.0.1", "::1");

        const auto client = co_await asyncio::net::TCPStream::connect(address)
            .andThen([&](asyncio::net::TCPStream &&stream) {
                return asyncio::net::tls::connect(std::move(stream), std::move(clientContext), name);
            });
        REQUIRE(client);
        REQUIRE(co_await task);
    }

    SECTION("mismatched name") {
        const auto name = GENERATE("example.com", "127.0.0.2", "::2");

        const auto client = co_await asyncio::net::TCPStream::connect(address)
            .andThen([&](asyncio::net::TCPStream &&stream) {
                return asyncio::net::tls::connect(std::move(stream), std::move(clientContext), name);
            });
        REQUIRE_FALSE(client);

        // The server side fails too, because the client aborts the handshake.
        REQUIRE_FALSE(co_await task);
    }
}
