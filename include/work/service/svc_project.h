/**
 * @file svc_project.h
 * @brief  测试服务 servie层接口
 * @author ljk5
 * @version 1.0
 * @date 2025-07-17 15:10:43
 * @copyright Copyright (c) 2025 Kewin Li
 */
#ifndef __KIT_SVC_PROJECT_H__
#define __KIT_SVC_PROJECT_H__

#include "domain/project.h"
#include "net/call_backs.h"
#include "domain/type.h"

#include <cstdint>
#include <vector>

namespace kit_domain
{
struct Project;
class ProjectRepoInterface;

class ProjectSvcInterface
{
public:
    ProjectSvcInterface(std::shared_ptr<ProjectRepoInterface> repo): repo_(repo) { }
    virtual ~ProjectSvcInterface() = default;

    virtual int64_t Add(kit_muduo::HttpContextPtr ctx, Project &domainPj) = 0;

    virtual bool Del(kit_muduo::HttpContextPtr ctx, int64_t pjId) = 0;

    virtual bool UpdateName(kit_muduo::HttpContextPtr ctx, int64_t project_id, const std::string& name) = 0;

    virtual bool UpdateStatus(kit_muduo::HttpContextPtr ctx, int64_t project_id, ProjectStatus status) = 0;

    virtual bool UpdateRuntimeState(kit_muduo::HttpContextPtr ctx, int64_t project_id, ProjectRuntimeState runtime_state, uint16_t listen_port) = 0;

    virtual Project GetById(kit_muduo::HttpContextPtr ctx, int64_t project_id) = 0;

    virtual std::vector<Project> GetByUser(kit_muduo::HttpContextPtr ctx, int64_t userId, ProjectStatus status, int32_t offset, int32_t limit) = 0;

    virtual std::vector<Project> GetAll(kit_muduo::HttpContextPtr ctx, int32_t offset, int32_t limit) = 0;

    virtual nlohmann::json GetPatternInfoById(kit_muduo::HttpContextPtr ctx, int64_t project_id) = 0;

    virtual bool UpdatePatternInfoWithProtocolWithdraw(kit_muduo::HttpContextPtr ctx, int64_t project_id, const nlohmann::json& pattern_info) = 0;

    virtual std::vector<Project> GetAllValid(kit_muduo::HttpContextPtr ctx) = 0;

    virtual std::vector<Project> GetAllActive(kit_muduo::HttpContextPtr ctx) = 0;

    virtual std::pair<std::vector<ProjectListItem>, int64_t> List(kit_muduo::HttpContextPtr ctx, const ProjectListQuery &query) = 0;

protected:
    std::shared_ptr<ProjectRepoInterface> repo_;
};

class ProjectService: public ProjectSvcInterface
{
public:
    ProjectService(std::shared_ptr<ProjectRepoInterface> repo);

    ~ProjectService();

    int64_t Add(kit_muduo::HttpContextPtr ctx, Project &domainPj) override;

    bool Del(kit_muduo::HttpContextPtr ctx, int64_t pjId) override;

    bool UpdateName(kit_muduo::HttpContextPtr ctx, int64_t project_id, const std::string& name) override;

    bool UpdateStatus(kit_muduo::HttpContextPtr ctx, int64_t project_id, ProjectStatus status) override;

    bool UpdateRuntimeState(kit_muduo::HttpContextPtr ctx, int64_t project_id, ProjectRuntimeState runtime_state, uint16_t listen_port) override;

    Project GetById(kit_muduo::HttpContextPtr ctx, int64_t project_id) override;

    std::vector<Project> GetByUser(kit_muduo::HttpContextPtr ctx, int64_t userId, ProjectStatus status, int32_t offset, int32_t limit) override;

    std::vector<Project> GetAll(kit_muduo::HttpContextPtr ctx, int32_t offset, int32_t limit) override;

    nlohmann::json GetPatternInfoById(kit_muduo::HttpContextPtr ctx, int64_t project_id) override;

    bool UpdatePatternInfoWithProtocolWithdraw(kit_muduo::HttpContextPtr ctx, int64_t project_id, const nlohmann::json& pattern_info) override;

    std::vector<Project> GetAllValid(kit_muduo::HttpContextPtr ctx) override;

    std::vector<Project> GetAllActive(kit_muduo::HttpContextPtr ctx) override;

    std::pair<std::vector<ProjectListItem>, int64_t> List(kit_muduo::HttpContextPtr ctx, const ProjectListQuery &query) override;
};


} // namespace kit_domain
#endif // __KIT_SVC_PROJECT_H__
