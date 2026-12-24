// 일반 명령에는 직접 범위에 드는 슬롯만 남긴다. 최적화와 저장형 추론은 원래 번호로 끝낸다.
class ExtendedOperands
{
    SFunctions& functions;
    SVars& variables;
    int lastDirect = -1;
    std::vector<int> constants;
    bool needed = false;

    // 네이티브 연결 이름은 로더가 실행 전에 읽으므로 직접 상수로 남겨야 한다.
    void PlaceLinkNames()
    {
        const int count = static_cast<int>(functions._staticVars.size());
        if (count <= functions.directConstants) return;
        std::vector<bool> pinned(count);
        for (const auto* fun : functions._funSequence)
        {
            const auto* code = fun->body.Data();
            for (int i = 0; i < fun->body.Count(); ++i)
            {
                const auto& op = code[i];
                const int name = op.op == NOP_NATIVECALL ? op.n1 : op.op == NOP_PTRCALL ? op.n2 : -1;
                if (IsCompileConstant(name)) pinned.at(StaticPoolIndex(name)) = true;
            }
        }
        constants.resize(count);
        for (int i = 0; i < count; ++i) constants[i] = i;
        int next = 0;
        for (int i = functions.directConstants; i < count; ++i)
        {
            if (!pinned[i]) continue;
            while (next < functions.directConstants && pinned[next]) ++next;
            CheckCompileRange("native link names", next, 0, functions.directConstants - 1);
            std::swap(constants[next], constants[i]);
            std::swap(functions._staticVars[next], functions._staticVars[i]);
            ++next;
        }
    }

    static unsigned Writes(const SCompileOperation& op)
    {
        if (const auto* typed = GetTypedOpInfo(op.Code())) return typed->writes;
        if (const auto* aggregate = GetAggregateOpInfo(op.Code()))
            return aggregate->shape == AggregateOpShape::Store ? 0 : 1;
        switch (op.op)
        {
        case NOP_MOV: case NOP_LOG_NOT: case NOP_VAR_CLEAR: case NOP_COMPARE:
        case NOP_STR_ADD: case NOP_TOSTRING: case NOP_TOINT: case NOP_TOFLOAT:
        case NOP_FMOV1: case NOP_CALL: case NOP_CLT_ALLOC: case NOP_ROW_LOAD:
            return 1;
        case NOP_NATIVECALL: case NOP_CLT_READ: return 4;
        case NOP_ROW_BOOL: return op.argFlag & ROW_BOOL_STORE ? 0 : 1;
        case NOP_ROW_LIST: return OperationSubCode(op.Code()) == static_cast<unsigned>(RowListOp::Load) ? 1 : 0;
        default: return 0;
        }
    }

    static SCompileOperation Transfer(eNOperation op, int local, int index)
    {
        SCompileOperation result = {op, 0, true, local, index, 0};
        return result;
    }

public:
    ExtendedOperands(SFunctions& f, SVars& v) : functions(f), variables(v) {}
    void Prepare()
    {
        if (variables._globalVarCount <= SHRT_MAX / 2 && functions._staticVars.size() <= SHRT_MAX + 1u) return;
        int cells = variables._globalVarCount;
        for (const auto& item : variables._globalStorage)
            cells += SlotWidth(StorageValueType(item.second.kind)) - 1;
        functions.directConstants = DirectConstantSlots(static_cast<int>(functions._staticVars.size()), cells);
        const int capacity = 65535 - functions.directConstants;
        lastDirect = -variables._globalVarCount - 1;
        if (cells > capacity)
        {
            int used = 0;
            for (int index = -2; index >= lastDirect; --index)
            {
                const auto entry = variables._globalStorage.find(index);
                used += entry == variables._globalStorage.end() ? 1 : SlotWidth(StorageValueType(entry->second.kind));
                if (used > capacity) { lastDirect = index + 1; break; }
            }
        }
        PlaceLinkNames();
        needed = !constants.empty() || lastDirect != -variables._globalVarCount - 1;
    }

    void Expand(SFunctionInfo& fun)
    {
        if (!needed) return;
        CompileCode output;
        std::vector<debug_info> lines;
        const int count = fun.body.Count();
        const auto* input = fun.body.Data();
        // 흔히 반복되는 저장형마다 한 명령 안에서 동시에 쓰는 수만큼만 슬롯을 잡는다.
        std::map<std::pair<SlotKind, u32>, std::vector<int>> scratch;
        std::vector<int> positions(count + 1), instruction(count);
        std::vector<std::pair<int, int>> operands;
        std::vector<SCompileOperation> stores;
        auto rewrite = [&](int& value, bool write, bool load)
        {
            const bool constant = IsCompileConstant(value);
            if (!constant && value >= lastDirect) return;
            const int index = constant ? (constants.empty() ? StaticPoolIndex(value) : constants.at(StaticPoolIndex(value))) : value;
            if (constant && index < functions.directConstants) { value = StaticCompileIndex(index); return; }
            for (const auto& entry : operands)
                if (entry.first == value) { value = entry.second; return; }
            SlotType type;
            if (constant) type = ConstantStorage(functions._staticVars.at(index));
            else type = variables._globalStorage.at(index);
            auto& slots = scratch[std::make_pair(type.kind, type.typeId)];
            int local = 0;
            for (int slot : slots)
            {
                bool busy = false;
                for (const auto& entry : operands) if (entry.second == slot) busy = true;
                if (!busy) { local = slot; break; }
            }
            if (!local)
            {
                local = COMPILE_LOCALTMP_VAR_BEGIN + static_cast<int>(fun._args.size()) + ++fun._localTempMax;
                CheckCompileRange("temporary variable slot", local, COMPILE_LOCALTMP_VAR_BEGIN, COMPILE_STATIC_VAR_BEGIN - 1);
                fun._storage[local] = type;
                slots.push_back(local);
            }
            operands.emplace_back(value, local);
            // 누적 연산은 목적지도 읽는다. 같은 전역을 다시 읽는 피연산자도 이 복사본을 쓴다.
            if (load) output.Emit(Transfer(constant ? NOP_LOADK : NOP_LOADG, local, index));
            if (write) stores.push_back(Transfer(NOP_STOREG, local, index));
            value = local;
        };
        for (int i = 0; i < count; ++i)
        {
            const int first = i;
            positions[i] = output.Count();
            operands.clear();
            stores.clear();
            SCompileOperation op = input[i];
            const bool pair = op.op == NOP_CLT_WRITE_REF;
            SCompileOperation tail = {};
            if (op.op == NOP_MOV && !op.wide && IsCompileConstant(op.n2) && !constants.empty())
            {
                const int index = constants.at(StaticPoolIndex(op.n2));
                if (index >= functions.directConstants) op = Transfer(NOP_LOADK, op.n1, index);
            }
            const unsigned writes = op.op == NOP_LOADK ? 1 : Writes(op);
            if (op.op != NOP_PREPARE_CALL && !IsRelativeJumpOp(op.Code()))
            {
                // 단순 대입이나 호출 결과는 이전 전역값을 읽을 필요가 없다.
                const bool replace = op.op == NOP_LOADK || op.op == NOP_VAR_CLEAR || op.op == NOP_CALL ||
                    (op.op == NOP_MOV && (op.wide || op.n1 != op.n2));
                rewrite(op.n1, (writes & 1) != 0, !replace);
            }
            if (!op.wide && op.op != NOP_PREPARE_CALL)
            {
                rewrite(op.n2, (writes & 2) != 0, true);
                if (op.op == NOP_JMP_RANGE)
                {
                    auto& range = functions._rangeJumps.at(op.n3);
                    rewrite(range._lower, false, true);
                    rewrite(range._upper, false, true);
                }
                else if (op.op == NOP_ROW_LIST)
                {
                    auto& access = functions._rowListAccesses.at(op.n3);
                    rewrite(access.row, false, true);
                    rewrite(access.item, false, true);
                }
                else if (op.op != NOP_FMOV2) rewrite(op.n3, (writes & 4) != 0, true);
            }
            if (pair)
            {
                // 연결 쓰기의 두 명령 사이에는 다른 명령을 끼울 수 없다.
                tail = input[i + 1];
                tail.n1 = op.n3;
                rewrite(tail.n2, false, true);
                rewrite(tail.n3, false, true);
            }
            instruction[i] = output.Count();
            output.Emit(op);
            if (pair)
            {
                ++i;
                positions[i] = instruction[i] = output.Count();
                output.Emit(tail);
            }
            for (const auto& store : stores) output.Emit(store);
            if (!fun.bodyLines.empty())
                lines.insert(lines.end(), output.Count() - positions[first], fun.bodyLines.at(first));
        }
        positions[count] = output.Count();
        auto* code = output.Data();
        for (int i = 0; i < count; ++i)
        {
            auto& op = code[instruction[i]];
            auto distance = [&](int offset) { return positions.at(i + 1 + offset) - instruction[i] - 1; };
            if (IsRelativeJumpOp(op.Code())) op.n1 = SFunctionInfo::JumpDistance(distance(op.n1));
            if (op.op == NOP_SWITCH)
            {
                auto& table = functions._switchTables.at(op.n1);
                table._defaultOffset = distance(table._defaultOffset);
                for (auto& item : table._cases) item._jumpOffset = distance(item._jumpOffset);
            }
        }
        for (auto& call : fun._calls) call.prepareOffset = positions.at(call.prepareOffset);
        for (auto& scope : fun._debugLocalScopes)
        {
            scope.beginOp = positions.at(scope.beginOp);
            scope.endOp = positions.at(scope.endOp);
        }
        for (auto& header : fun._debugSwitchHeaders) header.first = positions.at(header.first);
        functions.codeCount = CompileCode::CheckedCount(functions.codeCount - count, output.Count());
        fun._iCode_Size = output.Count();
        fun.body.Swap(output);
        fun.bodyLines.swap(lines);
    }
};
