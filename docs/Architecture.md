# Inference architecture (0.56)

The public Service schedules model/catalog operations and generation through
bounded native worker queues. ModelManager owns runtime/model loading; residency
and context caches remain below the service. llama.cpp/libmtmd implement native
text and media inference; the explicitly selected MLX adapter retains its Python
worker. Hardware/resource discovery and native media budgets remain here.

IPC and HTTP expose inference and a generic RpcHandler extension interface.
They neither construct an agent nor link iiDecision. Agent ownership, tools,
sessions, MCP, hooks, routing and decision policy belong to iiMultimodalAgent.
ServiceModel in that module adapts this Service without a reverse dependency.

Public contracts remain C++23 and the existing Qt Core/Network API. This module
extraction does not claim Qt removal. File creation retains iiFileProvider's
native/compatibility contracts. Installed inference consumers verify that neither
agent nor iiDecision targets are imported by find_package(iiLocalLLM).

See [module extraction](ModuleExtraction.md), [inference model management](ModelManagement.md),
[HTTP](HTTP.md), [IPC](IPC.md), and the [agent migration](../../iiMultimodalAgent/docs/Migration.md).

## 서비스 워커와 연결별 오류

- 대기열에서 꺼낸 작업이 실패하면 해당 요청의 거절 경로에 오류 코드를 전달한다. 알려진 오류 코드는 보존하고 그 밖의 예외는 `RuntimeFailure`로 처리한다. 거절 수신자의 예외가 다음 요청을 차단하지 않는다.
- 만료 시각 계산에 실패하면 다음 작업이나 종료 신호를 기다린다. 유휴 유지 관리가 반복해서 실패해도 즉시 재시도하는 루프에 빠지지 않는다. 대기열 잠금 밖에서 취소와 정리 콜백을 실행한다.
- 워커 안에서 마지막 서비스 소유자가 사라지면 공유 상태를 유지한 채 작업을 마친다. 외부 종료 경로에서는 워커 회수를 기다릴 수 있다. 시작에 실패한 HTTP 리스너는 대기를 깨우고 정리한다. 로컬 IPC 요청 처리나 결과 회수 중의 예외는 그 요청의 오류 응답으로 변환한다.

---
수정: Codex (GPT-6) · 2026-12-26 00:10 KST · 서비스 큐의 요청 실패, 유지 관리, 자기 종료 및 IPC 오류 계약을 명시한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-26T00:10:52+09:00 | 서비스 큐의 요청 실패, 유지 관리, 자기 종료 및 IPC 오류 계약을 명시한다.
