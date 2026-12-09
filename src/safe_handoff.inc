void handoff_current(const uint8_t* body,double tr[16]) {
    std::fill(tr,tr+16,0.0);tr[15]=1;
    for(int a=0;a<3;a++) {
        for(int b=0;b<3;b++)tr[b*4+a]=*reinterpret_cast<const double*>(body+kBodyBasis+a*0x20+b*8);
        tr[12+a]=*reinterpret_cast<const double*>(body+kBodyOrigin+a*8);
    }
}
void handoff_relative(const double from[16],const double to[16],const double part[16],double out[16]) {
    double delta[3][3]{};
    for(int a=0;a<3;a++)for(int b=0;b<3;b++)for(int k=0;k<3;k++)delta[a][b]+=to[k*4+a]*from[k*4+b];
    std::fill(out,out+16,0.0);out[15]=1;
    for(int a=0;a<3;a++) {
        out[12+a]=to[12+a];
        for(int b=0;b<3;b++) {
            out[12+a]+=delta[a][b]*(part[12+b]-from[12+b]);
            for(int k=0;k<3;k++)out[b*4+a]+=delta[a][k]*part[b*4+k];
        }
    }
}
// Game 1.15.28 on (g_fade_handoff): a vehicle goes back through fades onto the game's pose stream instead of the jump
// below. Every body is held where this PC has it (pose == driven target, the rule above), and each ring body's
// correction to the stream's latest sample (its suppressed post) is faded out over the game's 100 ticks as the samples
// come (post_kinematic_detour). False, nothing posted, when a body is too far from its sample or the rotation is
// unusable: the jump then. A ring body without a sample yet is held where it is, like the jump does.
bool fade_handoff(uint8_t* scene,Unit& u) {
    std::vector<push_fade::Correction> cs(u.parts.size());
    std::vector<bool> fades(u.parts.size(),false);
    double worst_m=0,worst_rad=0;
    for(size_t i=0;i<u.parts.size();i++) {
        const Part& p=u.parts[i];
        if(p.kind>=kJointPart || !p.replay_valid)continue;
        double cur[16];handoff_current(p.body,cur);
        if(!push_fade::correction(cur,p.replay,kFadeMaxM,kFadeMaxRad,cs[i]))return false;
        fades[i]=true;
        worst_m=std::max(worst_m,length3(cs[i].dp));worst_rad=std::max(worst_rad,cs[i].angle);
    }
    float zero[3]{};
    for(size_t i=0;i<u.parts.size();i++) {
        Part& p=u.parts[i];double cur[16];handoff_current(p.body,cur);
        g_orig_transform(scene,p.so,cur);g_orig_kin(scene,p.so,cur);
        g_set_lin(scene,p.so,zero);g_set_ang(scene,p.so,zero);
        drop_fade(p.so);
        if(fades[i]) {
            Fade f;f.so=p.so;f.vehicle=u.id;f.index=uint32_t(p.kind-kVehiclePart);f.start=g_ticks;f.c=cs[i];
            g_fades.push_back(f);
        }
    }
    u.faded=true;g_fade_handoffs++;
    g_fade_max_m=std::max(g_fade_max_m,worst_m);g_fade_max_rad=std::max(g_fade_max_rad,worst_rad);
    if(g_fade_logs<5) {
        g_fade_logs++;
        swlog("object push: vehicle %u handed back through the game's fade: %zu bodies held where they are, the largest "
              "correction to its stream %.3f m / %.3f rad fades out over %u ticks",u.id,u.parts.size(),worst_m,worst_rad,
              push_fade::kTicks);
    }
    return true;
}
void rebase_handoff(uint8_t* scene,Unit& u) {
    bool driven=false;for(const auto& p:u.parts)driven=driven || (p.saved_body_flags&(kFlagDriven|kFlagKinematic));
    if(!driven || !g_orig_transform || !g_orig_kin)return;
    if(u.vehicle && g_fade_handoff) {
        if(u.faded || fade_handoff(scene,u))return;
        g_fade_jumps++;
    }
    size_t n=u.parts.size();std::vector<std::array<double,16>> current(n),target(n);
    std::vector<int> anchor(n,-1);std::vector<const uint8_t*> bodies;
    for(size_t i=0;i<n;i++) {
        auto& p=u.parts[i];handoff_current(p.body,current[i].data());target[i]=current[i];bodies.push_back(p.body);
        if(p.kind<kJointPart) {
            anchor[i]=int(i);
            if(p.replay_valid)memcpy(target[i].data(),p.replay,sizeof p.replay);
        }
    }
    int refs=0;auto links=joints_among(bodies,refs);
    for(size_t pass=0;pass<n;pass++)for(auto [a,b]:links) {
        if(anchor[a]<0 && anchor[b]>=0)anchor[a]=anchor[b];
        if(anchor[b]<0 && anchor[a]>=0)anchor[b]=anchor[a];
    }
    for(size_t i=0;i<n;i++)if(u.parts[i].kind>=kJointPart && anchor[i]>=0) {
        int root=anchor[i];handoff_relative(current[root].data(),target[root].data(),current[i].data(),target[i].data());
    }
    double maximum=0;float zero[3]{};
    for(size_t i=0;i<n;i++) {
        auto& p=u.parts[i];double d[3];for(int a=0;a<3;a++)d[a]=target[i][12+a]-current[i][12+a];maximum=std::max(maximum,length3(d));
        // Queue BOTH states in the same event batch. World pose == driven target when Bullet derives velocity.
        g_orig_transform(scene,p.so,target[i].data());g_orig_kin(scene,p.so,target[i].data());
        g_set_lin(scene,p.so,zero);g_set_ang(scene,p.so,zero);
    }
    swlog("object push: safe handoff %s %u: %zu bodies rebased together, largest correction %.3f m; direct pose and driven target agree",u.vehicle?"vehicle":"object",u.id,n,maximum);
}
