#pragma once

/**
 * @file GameDbServiceImpl.h
 * @brief GameDB brpc：账号/角色/邮件等持久化
 *
 * Formal 下唯一允许直连 MySQL 的业务角色（及紧急 role=all）。
 */
#include "gamedb.pb.h"

class GameDbServiceImpl : public gdb::GameDbService {
public:
    void ListAccountCharacters(::google::protobuf::RpcController *, const gdb::CharacterCommand *,
        game::CharacterRoster *, ::google::protobuf::Closure *) override;
    void CreateAccountCharacter(::google::protobuf::RpcController *, const gdb::CharacterCommand *,
        game::CharacterRoster *, ::google::protobuf::Closure *) override;
    void SoftDeleteAccountCharacter(::google::protobuf::RpcController *, const gdb::CharacterCommand *,
        game::CharacterRoster *, ::google::protobuf::Closure *) override;
    void AuthorizeCharacter(::google::protobuf::RpcController *, const gdb::CharacterCommand *,
        game::CharacterRoster *, ::google::protobuf::Closure *) override;

    void ClaimMailAttachments(::google::protobuf::RpcController *controller,
                              const ::gdb::ClaimMailReq *request, ::gdb::ClaimMailRsp *response,
                              ::google::protobuf::Closure *done) override;
    void LookupAccount(::google::protobuf::RpcController *controller,
                       const ::gdb::LookupAccountReq *request, ::gdb::LookupAccountRsp *response,
                       ::google::protobuf::Closure *done) override;
    void RegisterAccount(::google::protobuf::RpcController *controller,
                         const ::gdb::RegisterAccountReq *request,
                         ::gdb::RegisterAccountRsp *response,
                         ::google::protobuf::Closure *done) override;

    void LoadPlayer(::google::protobuf::RpcController *controller,
                    const ::gdb::LoadPlayerReq *request, ::gdb::LoadPlayerRsp *response,
                    ::google::protobuf::Closure *done) override;
    void LoadInventory(::google::protobuf::RpcController *controller,
                       const ::gdb::LoadInventoryReq *request, ::gdb::LoadInventoryRsp *response,
                       ::google::protobuf::Closure *done) override;
    void ApplyAssetMutation(::google::protobuf::RpcController *controller,
                            const ::gdb::AssetMutationReq *request,
                            ::gdb::AssetMutationRsp *response,
                            ::google::protobuf::Closure *done) override;
    void SavePlayerSnapshot(::google::protobuf::RpcController *controller,
                            const ::gdb::SavePlayerSnapshotReq *request,
                            ::gdb::SavePlayerSnapshotRsp *response,
                            ::google::protobuf::Closure *done) override;
    void FlushPlayer(::google::protobuf::RpcController *controller,
                     const ::gdb::FlushPlayerReq *request, ::gdb::FlushPlayerRsp *response,
                     ::google::protobuf::Closure *done) override;
    void QueryOperationResult(::google::protobuf::RpcController *controller,
                              const ::gdb::QueryOperationResultReq *request,
                              ::gdb::QueryOperationResultRsp *response,
                              ::google::protobuf::Closure *done) override;
    void LoadPlayerProfile(::google::protobuf::RpcController *controller,
                           const ::gdb::LoadPlayerProfileReq *request,
                           ::gdb::LoadPlayerProfileRsp *response,
                           ::google::protobuf::Closure *done) override;
    void SavePlayerProfile(::google::protobuf::RpcController *controller,
                           const ::gdb::SavePlayerProfileReq *request,
                           ::gdb::SavePlayerProfileRsp *response,
                           ::google::protobuf::Closure *done) override;
    void LoadLastSafePosition(::google::protobuf::RpcController *controller,
                              const ::gdb::LoadLastSafePositionReq *request,
                              ::gdb::LoadLastSafePositionRsp *response,
                              ::google::protobuf::Closure *done) override;
    void SaveLastSafePosition(::google::protobuf::RpcController *controller,
                              const ::gdb::SaveLastSafePositionReq *request,
                              ::gdb::SaveLastSafePositionRsp *response,
                              ::google::protobuf::Closure *done) override;
    void LoadPlayerBrief(::google::protobuf::RpcController *controller,
                         const ::gdb::LoadPlayerBriefReq *request,
                         ::gdb::LoadPlayerBriefRsp *response,
                         ::google::protobuf::Closure *done) override;
    void HandleGameFrame(::google::protobuf::RpcController *controller,
                         const ::gdb::HandleGameFrameReq *request,
                         ::gdb::HandleGameFrameRsp *response,
                         ::google::protobuf::Closure *done) override;
    void FriendOp(::google::protobuf::RpcController *controller, const ::gdb::FriendOpReq *request,
                  ::gdb::FriendOpRsp *response, ::google::protobuf::Closure *done) override;
};
