// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。
// 契约: CThostFtdcTraderApi 纯虚方法全集减去 fake_trader_api.h 中的手写 override。

#include "fake_trader_api.h"

namespace dztrader::ctp::test {

int FakeTraderApi::Join() { return 0; }

const char* FakeTraderApi::GetTradingDay() { return nullptr; }

void FakeTraderApi::GetFrontInfo(CThostFtdcFrontInfoField*) {}

void FakeTraderApi::RegisterNameServer(char*) {}

void FakeTraderApi::RegisterFensUserInfo(CThostFtdcFensUserInfoField*) {}

int FakeTraderApi::RegisterUserSystemInfo(CThostFtdcUserSystemInfoField*) { return 0; }

int FakeTraderApi::SubmitUserSystemInfo(CThostFtdcUserSystemInfoField*) { return 0; }

int FakeTraderApi::RegisterWechatUserSystemInfo(CThostFtdcWechatUserSystemInfoField*) { return 0; }

int FakeTraderApi::SubmitWechatUserSystemInfo(CThostFtdcWechatUserSystemInfoField*) { return 0; }

int FakeTraderApi::ReqUserLogout(CThostFtdcUserLogoutField*, int) { return 0; }

int FakeTraderApi::ReqUserPasswordUpdate(CThostFtdcUserPasswordUpdateField*, int) { return 0; }

int FakeTraderApi::ReqTradingAccountPasswordUpdate(CThostFtdcTradingAccountPasswordUpdateField*,
                                                   int) {
    return 0;
}

int FakeTraderApi::ReqUserAuthMethod(CThostFtdcReqUserAuthMethodField*, int) { return 0; }

int FakeTraderApi::ReqGenUserCaptcha(CThostFtdcReqGenUserCaptchaField*, int) { return 0; }

int FakeTraderApi::ReqGenUserText(CThostFtdcReqGenUserTextField*, int) { return 0; }

int FakeTraderApi::ReqUserLoginWithCaptcha(CThostFtdcReqUserLoginWithCaptchaField*, int) {
    return 0;
}

int FakeTraderApi::ReqUserLoginWithText(CThostFtdcReqUserLoginWithTextField*, int) { return 0; }

int FakeTraderApi::ReqUserLoginWithOTP(CThostFtdcReqUserLoginWithOTPField*, int) { return 0; }

int FakeTraderApi::ReqParkedOrderInsert(CThostFtdcParkedOrderField*, int) { return 0; }

int FakeTraderApi::ReqParkedOrderAction(CThostFtdcParkedOrderActionField*, int) { return 0; }

int FakeTraderApi::ReqQryMaxOrderVolume(CThostFtdcQryMaxOrderVolumeField*, int) { return 0; }

int FakeTraderApi::ReqRemoveParkedOrder(CThostFtdcRemoveParkedOrderField*, int) { return 0; }

int FakeTraderApi::ReqRemoveParkedOrderAction(CThostFtdcRemoveParkedOrderActionField*, int) {
    return 0;
}

int FakeTraderApi::ReqExecOrderInsert(CThostFtdcInputExecOrderField*, int) { return 0; }

int FakeTraderApi::ReqExecOrderAction(CThostFtdcInputExecOrderActionField*, int) { return 0; }

int FakeTraderApi::ReqForQuoteInsert(CThostFtdcInputForQuoteField*, int) { return 0; }

int FakeTraderApi::ReqQuoteInsert(CThostFtdcInputQuoteField*, int) { return 0; }

int FakeTraderApi::ReqQuoteAction(CThostFtdcInputQuoteActionField*, int) { return 0; }

int FakeTraderApi::ReqBatchOrderAction(CThostFtdcInputBatchOrderActionField*, int) { return 0; }

int FakeTraderApi::ReqOptionSelfCloseInsert(CThostFtdcInputOptionSelfCloseField*, int) { return 0; }

int FakeTraderApi::ReqOptionSelfCloseAction(CThostFtdcInputOptionSelfCloseActionField*, int) {
    return 0;
}

int FakeTraderApi::ReqCombActionInsert(CThostFtdcInputCombActionField*, int) { return 0; }

int FakeTraderApi::ReqQryOrder(CThostFtdcQryOrderField*, int) { return 0; }

int FakeTraderApi::ReqQryTrade(CThostFtdcQryTradeField*, int) { return 0; }

int FakeTraderApi::ReqQryInvestor(CThostFtdcQryInvestorField*, int) { return 0; }

int FakeTraderApi::ReqQryTradingCode(CThostFtdcQryTradingCodeField*, int) { return 0; }

int FakeTraderApi::ReqQryInstrumentMarginRate(CThostFtdcQryInstrumentMarginRateField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInstrumentCommissionRate(CThostFtdcQryInstrumentCommissionRateField*,
                                                  int) {
    return 0;
}

int FakeTraderApi::ReqQryUserSession(CThostFtdcQryUserSessionField*, int) { return 0; }

int FakeTraderApi::ReqQryExchange(CThostFtdcQryExchangeField*, int) { return 0; }

int FakeTraderApi::ReqQryProduct(CThostFtdcQryProductField*, int) { return 0; }

int FakeTraderApi::ReqQryDepthMarketData(CThostFtdcQryDepthMarketDataField*, int) { return 0; }

int FakeTraderApi::ReqQryTraderOffer(CThostFtdcQryTraderOfferField*, int) { return 0; }

int FakeTraderApi::ReqQryTransferBank(CThostFtdcQryTransferBankField*, int) { return 0; }

int FakeTraderApi::ReqQryInvestorPositionDetail(CThostFtdcQryInvestorPositionDetailField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryNotice(CThostFtdcQryNoticeField*, int) { return 0; }

int FakeTraderApi::ReqQrySettlementInfoConfirm(CThostFtdcQrySettlementInfoConfirmField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorPositionCombineDetail(
    CThostFtdcQryInvestorPositionCombineDetailField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryCFMMCTradingAccountKey(CThostFtdcQryCFMMCTradingAccountKeyField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryEWarrantOffset(CThostFtdcQryEWarrantOffsetField*, int) { return 0; }

int FakeTraderApi::ReqQryInvestorProductGroupMargin(CThostFtdcQryInvestorProductGroupMarginField*,
                                                    int) {
    return 0;
}

int FakeTraderApi::ReqQryExchangeMarginRate(CThostFtdcQryExchangeMarginRateField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryExchangeMarginRateAdjust(CThostFtdcQryExchangeMarginRateAdjustField*,
                                                  int) {
    return 0;
}

int FakeTraderApi::ReqQryExchangeRate(CThostFtdcQryExchangeRateField*, int) { return 0; }

int FakeTraderApi::ReqQrySecAgentACIDMap(CThostFtdcQrySecAgentACIDMapField*, int) { return 0; }

int FakeTraderApi::ReqQryProductExchRate(CThostFtdcQryProductExchRateField*, int) { return 0; }

int FakeTraderApi::ReqQryProductGroup(CThostFtdcQryProductGroupField*, int) { return 0; }

int FakeTraderApi::ReqQryMMInstrumentCommissionRate(CThostFtdcQryMMInstrumentCommissionRateField*,
                                                    int) {
    return 0;
}

int FakeTraderApi::ReqQryMMOptionInstrCommRate(CThostFtdcQryMMOptionInstrCommRateField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInstrumentOrderCommRate(CThostFtdcQryInstrumentOrderCommRateField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySecAgentTradingAccount(CThostFtdcQryTradingAccountField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySecAgentCheckMode(CThostFtdcQrySecAgentCheckModeField*, int) { return 0; }

int FakeTraderApi::ReqQrySecAgentTradeInfo(CThostFtdcQrySecAgentTradeInfoField*, int) { return 0; }

int FakeTraderApi::ReqQryOptionInstrTradeCost(CThostFtdcQryOptionInstrTradeCostField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryOptionInstrCommRate(CThostFtdcQryOptionInstrCommRateField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryExecOrder(CThostFtdcQryExecOrderField*, int) { return 0; }

int FakeTraderApi::ReqQryForQuote(CThostFtdcQryForQuoteField*, int) { return 0; }

int FakeTraderApi::ReqQryQuote(CThostFtdcQryQuoteField*, int) { return 0; }

int FakeTraderApi::ReqQryOptionSelfClose(CThostFtdcQryOptionSelfCloseField*, int) { return 0; }

int FakeTraderApi::ReqQryInvestUnit(CThostFtdcQryInvestUnitField*, int) { return 0; }

int FakeTraderApi::ReqQryCombInstrumentGuard(CThostFtdcQryCombInstrumentGuardField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryCombAction(CThostFtdcQryCombActionField*, int) { return 0; }

int FakeTraderApi::ReqQryTransferSerial(CThostFtdcQryTransferSerialField*, int) { return 0; }

int FakeTraderApi::ReqQryAccountregister(CThostFtdcQryAccountregisterField*, int) { return 0; }

int FakeTraderApi::ReqQryContractBank(CThostFtdcQryContractBankField*, int) { return 0; }

int FakeTraderApi::ReqQryParkedOrder(CThostFtdcQryParkedOrderField*, int) { return 0; }

int FakeTraderApi::ReqQryParkedOrderAction(CThostFtdcQryParkedOrderActionField*, int) { return 0; }

int FakeTraderApi::ReqQryTradingNotice(CThostFtdcQryTradingNoticeField*, int) { return 0; }

int FakeTraderApi::ReqQryBrokerTradingParams(CThostFtdcQryBrokerTradingParamsField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryBrokerTradingAlgos(CThostFtdcQryBrokerTradingAlgosField*, int) {
    return 0;
}

int FakeTraderApi::ReqQueryCFMMCTradingAccountToken(CThostFtdcQueryCFMMCTradingAccountTokenField*,
                                                    int) {
    return 0;
}

int FakeTraderApi::ReqFromBankToFutureByFuture(CThostFtdcReqTransferField*, int) { return 0; }

int FakeTraderApi::ReqFromFutureToBankByFuture(CThostFtdcReqTransferField*, int) { return 0; }

int FakeTraderApi::ReqQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryClassifiedInstrument(CThostFtdcQryClassifiedInstrumentField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryCombPromotionParam(CThostFtdcQryCombPromotionParamField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRiskSettleInvstPosition(CThostFtdcQryRiskSettleInvstPositionField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRiskSettleProductStatus(CThostFtdcQryRiskSettleProductStatusField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMFutureParameter(CThostFtdcQrySPBMFutureParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMOptionParameter(CThostFtdcQrySPBMOptionParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMIntraParameter(CThostFtdcQrySPBMIntraParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMInterParameter(CThostFtdcQrySPBMInterParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMPortfDefinition(CThostFtdcQrySPBMPortfDefinitionField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPBMInvestorPortfDef(CThostFtdcQrySPBMInvestorPortfDefField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorPortfMarginRatio(CThostFtdcQryInvestorPortfMarginRatioField*,
                                                  int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorProdSPBMDetail(CThostFtdcQryInvestorProdSPBMDetailField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorCommoditySPMMMargin(CThostFtdcQryInvestorCommoditySPMMMarginField*,
                                                     int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorCommodityGroupSPMMMargin(
    CThostFtdcQryInvestorCommodityGroupSPMMMarginField*, int) {
    return 0;
}

int FakeTraderApi::ReqQrySPMMInstParam(CThostFtdcQrySPMMInstParamField*, int) { return 0; }

int FakeTraderApi::ReqQrySPMMProductParam(CThostFtdcQrySPMMProductParamField*, int) { return 0; }

int FakeTraderApi::ReqQrySPBMAddOnInterParameter(CThostFtdcQrySPBMAddOnInterParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSCombProductInfo(CThostFtdcQryRCAMSCombProductInfoField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSInstrParameter(CThostFtdcQryRCAMSInstrParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSIntraParameter(CThostFtdcQryRCAMSIntraParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSInterParameter(CThostFtdcQryRCAMSInterParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSShortOptAdjustParam(CThostFtdcQryRCAMSShortOptAdjustParamField*,
                                                  int) {
    return 0;
}

int FakeTraderApi::ReqQryRCAMSInvestorCombPosition(CThostFtdcQryRCAMSInvestorCombPositionField*,
                                                   int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorProdRCAMSMargin(CThostFtdcQryInvestorProdRCAMSMarginField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRULEInstrParameter(CThostFtdcQryRULEInstrParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRULEIntraParameter(CThostFtdcQryRULEIntraParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryRULEInterParameter(CThostFtdcQryRULEInterParameterField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorProdRULEMargin(CThostFtdcQryInvestorProdRULEMarginField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorPortfSetting(CThostFtdcQryInvestorPortfSettingField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryInvestorInfoCommRec(CThostFtdcQryInvestorInfoCommRecField*, int) {
    return 0;
}

int FakeTraderApi::ReqQryCombLeg(CThostFtdcQryCombLegField*, int) { return 0; }

int FakeTraderApi::ReqOffsetSetting(CThostFtdcInputOffsetSettingField*, int) { return 0; }

int FakeTraderApi::ReqCancelOffsetSetting(CThostFtdcInputOffsetSettingField*, int) { return 0; }

int FakeTraderApi::ReqQryOffsetSetting(CThostFtdcQryOffsetSettingField*, int) { return 0; }

int FakeTraderApi::ReqGenSMSCode(CThostFtdcReqGenSMSCodeField*, int) { return 0; }

int FakeTraderApi::ReqSpdApply(CThostFtdcInputSpdApplyField*, int) { return 0; }

int FakeTraderApi::ReqSpdApplyAction(CThostFtdcInputSpdApplyActionField*, int) { return 0; }

int FakeTraderApi::ReqQrySpdApply(CThostFtdcQrySpdApplyField*, int) { return 0; }

int FakeTraderApi::ReqHedgeCfm(CThostFtdcInputHedgeCfmField*, int) { return 0; }

int FakeTraderApi::ReqHedgeCfmAction(CThostFtdcInputHedgeCfmActionField*, int) { return 0; }

int FakeTraderApi::ReqQryHedgeCfm(CThostFtdcQryHedgeCfmField*, int) { return 0; }

}  // namespace dztrader::ctp::test
