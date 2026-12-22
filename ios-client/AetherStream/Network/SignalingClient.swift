import Foundation

final class SignalingClient {
    var onJson: (([String: Any]) -> Void)?
    var onState: ((Bool, String) -> Void)?

    private var task: URLSessionWebSocketTask?
    private var session: URLSession?
    private var pingTimer: DispatchSourceTimer?
    private var active = false

    func connect(urlString: String) {
        disconnect()
        guard let url = URL(string: urlString), url.scheme == "ws" || url.scheme == "wss" else {
            onState?(false, "Invalid signaling URL")
            return
        }
        active = true
        let sess = URLSession(configuration: .default)
        let ws = sess.webSocketTask(with: url)
        self.session = sess
        self.task = ws
        ws.resume()
        onState?(true, "Signaling connected")
        receiveNext()
        startKeepalive()
    }

    func send(_ object: [String: Any]) {
        guard active, let task = task,
              let data = try? JSONSerialization.data(withJSONObject: object),
              let text = String(data: data, encoding: .utf8) else {
            return
        }
        task.send(.string(text)) { _ in }
    }

    func disconnect() {
        active = false
        pingTimer?.cancel()
        pingTimer = nil
        task?.cancel(with: .normalClosure, reason: nil)
        task = nil
        session?.invalidateAndCancel()
        session = nil
    }

    private func receiveNext() {
        guard active, let task = task else { return }
        task.receive { [weak self] result in
            guard let self = self, self.active else { return }
            switch result {
            case .success(let message):
                if case .string(let text) = message,
                   let data = text.data(using: .utf8),
                   let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                    self.onJson?(obj)
                }
                self.receiveNext()
            case .failure(let err):
                self.onState?(false, err.localizedDescription)
            }
        }
    }

    private func startKeepalive() {
        let timer = DispatchSource.makeTimerSource(queue: .global(qos: .utility))
        timer.schedule(deadline: .now() + 15, repeating: 15)
        timer.setEventHandler { [weak self] in
            guard let self = self, self.active else { return }
            self.send(["type": "ping", "ts": Int(Date().timeIntervalSince1970 * 1000)])
        }
        timer.resume()
        pingTimer = timer
    }
}
