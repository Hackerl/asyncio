#include <asyncio/net/net.h>
#include <zero/strings.h>
#include <algorithm>

#ifdef _WIN32
#include <netioapi.h>
#elifdef __linux__
#include <net/if.h>
#include <netinet/in.h>
#elifdef __APPLE__
#include <net/if.h>
#endif

#if defined(__unix__) || defined(__APPLE__)
#include <sys/un.h>
#endif

std::expected<asyncio::net::IPv4Address, std::error_code>
asyncio::net::IPv4Address::from(const std::string &ip, const std::uint16_t port) {
    const auto ipv4 = zero::os::net::parseIPv4(ip);
    Z_EXPECT(ipv4);
    return IPv4Address{.ip = *ipv4, .port = port};
}

asyncio::net::IPv6Address asyncio::net::IPv6Address::from(const IPv4Address &ipv4) {
    IPv6Address address;

    address.ip[10] = std::byte{255};
    address.ip[11] = std::byte{255};
    address.port = ipv4.port;

    std::ranges::copy(ipv4.ip, address.ip.begin() + 12);

    return address;
}

std::expected<asyncio::net::IPv6Address, std::error_code>
asyncio::net::IPv6Address::from(const std::string &ip, const std::uint16_t port) {
    const auto pos = ip.find_last_of('%');

    const auto ipv6 = zero::os::net::parseIPv6(ip.substr(0, pos));
    Z_EXPECT(ipv6);

    if (pos == std::string::npos)
        return IPv6Address{.ip = *ipv6, .port = port};

    return IPv6Address{.ip = *ipv6, .port = port, .zone = ip.substr(pos + 1)};
}

std::expected<asyncio::net::IPAddress, std::error_code>
asyncio::net::ipAddressFrom(const std::string &ip, const std::uint16_t port) {
    if (auto result = IPv6Address::from(ip, port))
        return *result;

    return IPv4Address::from(ip, port);
}

std::expected<asyncio::net::Address, std::error_code>
asyncio::net::addressFrom(const sockaddr *addr, const socklen_t length) {
    switch (addr->sa_family) {
    case AF_INET: {
        if (length != 0 && length != sizeof(sockaddr_in))
            return std::unexpected{ParseAddressError::InvalidArgument};

        const auto address = reinterpret_cast<const sockaddr_in *>(addr);

        IPv4Address ipv4;

        std::memcpy(ipv4.ip.data(), &address->sin_addr, sizeof(in_addr));
        ipv4.port = ntohs(address->sin_port);

        return ipv4;
    }

    case AF_INET6: {
        if (length != 0 && length != sizeof(sockaddr_in6))
            return std::unexpected{ParseAddressError::InvalidArgument};

        const auto address = reinterpret_cast<const sockaddr_in6 *>(addr);

        IPv6Address ipv6;

        std::memcpy(ipv6.ip.data(), &address->sin6_addr, sizeof(in6_addr));
        ipv6.port = ntohs(address->sin6_port);

        if (address->sin6_scope_id == 0)
            return ipv6;

        std::array<char, IF_NAMESIZE + 1> name{};

        // On Windows, `if_indextoname` comes from iphlpapi and leaves `errno` unset, which could yield an error code
        // of 0.
        if (!if_indextoname(address->sin6_scope_id, name.data())) {
#ifdef _WIN32
            return std::unexpected{make_error_code(std::errc::no_such_device)};
#else
            return std::unexpected{std::error_code{errno, std::generic_category()}};
#endif
        }

        ipv6.zone = name.data();
        return ipv6;
    }

#if defined(__unix__) || defined(__APPLE__)
    case AF_UNIX: {
        if (length < sizeof(sa_family_t))
            return std::unexpected{ParseAddressError::InvalidArgument};

        if (length == sizeof(sa_family_t))
            return UnixAddress{};

        const auto address = reinterpret_cast<const sockaddr_un *>(addr);

        if (address->sun_path[0] == '\0')
            return UnixAddress{
                fmt::format("@{}", std::string_view{address->sun_path + 1, length - sizeof(sa_family_t) - 1})
            };

        return UnixAddress{address->sun_path};
    }
#endif

    default:
        return std::unexpected{ParseAddressError::AddressFamilyNotSupported};
    }
}

std::expected<asyncio::net::SocketAddress, std::error_code>
asyncio::net::socketAddressFrom(const Address &address) {
    return std::visit(
        []<typename T>(const T &arg) -> std::expected<SocketAddress, std::error_code> {
            auto addr = std::unique_ptr<sockaddr, decltype(&std::free)>(
                static_cast<sockaddr *>(std::malloc(sizeof(sockaddr_storage))),
                std::free
            );

            if (!addr)
                throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

            std::memset(addr.get(), 0, sizeof(sockaddr_storage));

            if constexpr (std::is_same_v<T, IPv4Address>) {
                const auto ptr = reinterpret_cast<sockaddr_in *>(addr.get());

                ptr->sin_family = AF_INET;
                ptr->sin_port = htons(arg.port);
                std::memcpy(&ptr->sin_addr, arg.ip.data(), sizeof(in_addr));

                return SocketAddress{std::move(addr), static_cast<socklen_t>(sizeof(sockaddr_in))};
            }
            else if constexpr (std::is_same_v<T, IPv6Address>) {
                const auto ptr = reinterpret_cast<sockaddr_in6 *>(addr.get());

                ptr->sin6_family = AF_INET6;
                ptr->sin6_port = htons(arg.port);
                std::memcpy(&ptr->sin6_addr, arg.ip.data(), sizeof(in6_addr));

                if (!arg.zone)
                    return SocketAddress{std::move(addr), static_cast<socklen_t>(sizeof(sockaddr_in6))};

                const auto &zone = *arg.zone;

                // RFC 4007 11.2 allows the zone to be a numeric index as well as an interface name, and the index is
                // the common form on Windows.
                if (!zone.empty() && std::ranges::all_of(zone, [](const unsigned char c) { return std::isdigit(c); })) {
                    const auto index = zero::strings::toNumber<std::uint32_t>(zone);
                    Z_EXPECT(index);

                    ptr->sin6_scope_id = *index;
                    return SocketAddress{std::move(addr), static_cast<socklen_t>(sizeof(sockaddr_in6))};
                }

                const auto index = if_nametoindex(zone.c_str());

                // On Windows, `if_nametoindex` comes from iphlpapi and leaves `errno` unset, which could yield an
                // error code of 0.
                if (!index) {
#ifdef _WIN32
                    return std::unexpected{make_error_code(std::errc::no_such_device)};
#else
                    return std::unexpected{std::error_code{errno, std::generic_category()}};
#endif
                }

                ptr->sin6_scope_id = index;
                return SocketAddress{std::move(addr), static_cast<socklen_t>(sizeof(sockaddr_in6))};
            }
#if defined(__unix__) || defined(__APPLE__)
            else if constexpr (std::is_same_v<T, UnixAddress>) {
                const auto ptr = reinterpret_cast<sockaddr_un *>(addr.get());
                const auto &path = arg.path;

                if (path.empty() || path.length() - (path.front() == '@' ? 1 : 0) >= sizeof(sockaddr_un::sun_path))
                    return std::unexpected{ConvertToSocketAddressError::InvalidArgument};

                ptr->sun_family = AF_UNIX;
                std::memcpy(ptr->sun_path, path.c_str(), path.length());

                socklen_t length = sizeof(sa_family_t) + path.length() + 1;

                if (path.front() == '@') {
                    --length;
                    ptr->sun_path[0] = '\0';
                }

                return SocketAddress{std::move(addr), length};
            }
#endif
            else {
                return std::unexpected{ConvertToSocketAddressError::AddressFamilyNotSupported};
            }
        },
        address
    );
}

Z_DEFINE_ERROR_CATEGORY_INSTANCES(asyncio::net::ParseAddressError, asyncio::net::ConvertToSocketAddressError)
