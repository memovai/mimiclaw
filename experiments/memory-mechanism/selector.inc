/* Matched-format mechanism ablation. No store, timestamp, or hit mutation.
 * Native score/group functions reused; synthetic fixed one-day recency spacing.
 * Output insertion order is shared across arms, independent of selection order. */
size_t profile_mechanism_render(char *buf, size_t size, size_t budget,
                               const char *query, int mode)
{
    if (!buf || !size || !s_slots || mode<0 || mode>3) return 0;
    buf[0]=0; if (budget>size-1) budget=size-1;
    int scores[PROFILE_MAX_SLOTS]; bool taken[PROFILE_MAX_SLOTS]={0};
    bool selected[PROFILE_MAX_SLOTS]={0};
    const int64_t fixed_now=1700000000;
    for(size_t i=0;i<s_count;i++) {
        profile_slot_t copy=s_slots[i]; copy.hits=0;
        copy.updated_ts=fixed_now-(int64_t)(s_count-1-i)*86400;
        scores[i]=slot_score(&copy,mode>=2?query:NULL,fixed_now);
    }
    size_t used=0;
    for(size_t step=0;step<s_count;step++) {
        int best=-1;
        for(size_t i=0;i<s_count;i++) if(!taken[i] &&
          (best<0 || (mode==0 ? i>(size_t)best : scores[i]>scores[best]))) best=(int)i;
        if(best<0) break;
        int members[PROFILE_MAX_SLOTS]; size_t count=0,need=0;
        char group[PROFILE_KEY_MAX]; group_key(s_slots[best].key,group,sizeof(group));
        for(size_t i=0;i<s_count;i++) {
            char candidate[PROFILE_KEY_MAX];group_key(s_slots[i].key,candidate,sizeof(candidate));
            if(!taken[i] && ((mode==3 && !strcmp(group,candidate)) || (mode!=3 && i==(size_t)best))) {
                members[count++]=(int)i; taken[i]=true;
                need+=strlen(s_slots[i].key)+strlen(s_slots[i].value)+5;
            }
        }
        if(need>budget-used) { if(mode==0) break; else continue; }
        used+=need;
        for(size_t j=0;j<count;j++) selected[members[j]]=true;
    }
    size_t off=0;
    for(size_t i=0;i<s_count;i++) if(selected[i]) {
        int n=snprintf(buf+off,size-off,"- %s: %s\n",s_slots[i].key,s_slots[i].value);
        if(n<0 || (size_t)n>=size-off) return 0;
        off+=(size_t)n;
    }
    return off;
}
