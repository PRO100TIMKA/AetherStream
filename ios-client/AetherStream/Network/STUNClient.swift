import Darwin
import Foundation

struct Endpoint: Hashable {
    let ip: String
    let port: UInt16
}

enum STUNClient {
    static func discoverPublicIPv4(stunHost: String = "stun.l.google.com", stunPort: UInt16 = 19302, timeoutMs: Int32 = 1200) -> Endpoint? {
        let sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
        guard sock >= 0 else { return nil }
        defer { close(sock) }

        var tv = timeval(tv_sec: Int(timeoutMs / 1000), tv_usec: Int32((timeoutMs % 1000) * 1000))
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        guard let dst = resolveIPv4(host: stunHost, port: stunPort) else { return nil }

        var req = [UInt8](repeating: 0, count: 20)
        req[0] = 0x00; req[1] = 0x01 // Binding Request
        req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42 // Magic Cookie
        var tx = [UInt8](repeating: 0, count: 12)
        _ = SecRandomCopyBytes(kSecRandomDefault, 12, &tx)
        for i in 0..<12 { req[8 + i] = tx[i] }

        var dstCopy = dst
        let sent = withUnsafePointer(to: &dstCopy) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                sendto(sock, req, req.count, 0, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard sent == req.count else { return nil }

        var resp = [UInt8](repeating: 0, count: 512)
        let n = recvfrom(sock, &resp, resp.count, 0, nil, nil)
        guard n >= 20, resp[0] == 0x01, resp[1] == 0x01 else { return nil }
        for i in 0..<12 where resp[8 + i] != tx[i] { return nil }

        let msgLen = Int(resp[2]) << 8 | Int(resp[3])
        var pos = 20
        let limit = min(n, 20 + msgLen)

        while pos + 4 <= limit {
            let attrType = (UInt16(resp[pos]) << 8) | UInt16(resp[pos + 1])
            let attrLen = Int((UInt16(resp[pos + 2]) << 8) | UInt16(resp[pos + 3]))
            pos += 4
            guard pos + attrLen <= limit else { break }
            if (attrType == 0x0020 || attrType == 0x0001), attrLen >= 8, resp[pos + 1] == 0x01 {
                var port = (UInt16(resp[pos + 2]) << 8) | UInt16(resp[pos + 3])
                var ip = [resp[pos + 4], resp[pos + 5], resp[pos + 6], resp[pos + 7]]
                if attrType == 0x0020 {
                    port ^= 0x2112
                    ip[0] ^= 0x21; ip[1] ^= 0x12; ip[2] ^= 0xA4; ip[3] ^= 0x42
                }
                return Endpoint(ip: "\(ip[0]).\(ip[1]).\(ip[2]).\(ip[3])", port: port)
            }
            pos += (attrLen + 3) & ~3
        }
        return nil
    }

    static func localIPv4Addresses() -> [String] {
        var result: [String] = []
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifaddr) == 0, let first = ifaddr else { return result }
        defer { freeifaddrs(ifaddr) }

        var ptr: UnsafeMutablePointer<ifaddrs>? = first
        while let cur = ptr {
            defer { ptr = cur.pointee.ifa_next }
            guard let addr = cur.pointee.ifa_addr, addr.pointee.sa_family == UInt8(AF_INET) else { continue }
            let flags = Int32(cur.pointee.ifa_flags)
            guard (flags & IFF_UP) != 0, (flags & IFF_LOOPBACK) == 0 else { continue }

            var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
            if getnameinfo(addr, socklen_t(addr.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                let ip = String(cString: host)
                if !ip.hasPrefix("169.254.") {
                    result.append(ip)
                }
            }
        }
        return result
    }

    static func resolveIPv4(host: String, port: UInt16) -> sockaddr_in? {
        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian

        if inet_pton(AF_INET, host, &addr.sin_addr) == 1 {
            return addr
        }

        var hints = addrinfo()
        hints.ai_family = AF_INET
        hints.ai_socktype = SOCK_DGRAM
        var res: UnsafeMutablePointer<addrinfo>?
        guard getaddrinfo(host, nil, &hints, &res) == 0, let first = res else {
            return nil
        }
        defer { freeaddrinfo(res) }
        if let sin = first.pointee.ai_addr?.withMemoryRebound(to: sockaddr_in.self, capacity: 1, { $0.pointee }) {
            addr.sin_addr = sin.sin_addr
            return addr
        }
        return nil
    }
}
